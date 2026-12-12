
use std::fs;
use std::future::Future;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use matrix_sdk::encryption::recovery::RecoveryError;
use matrix_sdk::encryption::secret_storage::{ImportError, SecretStorageError};
use matrix_sdk_base::crypto::secret_storage::DecodeError;
use serde::{Deserialize, Serialize};

/// Whether a Sessions row is trusted, from matrix-sdk's own predicates.
///
/// The two flags are wrong in opposite rows, so neither serves alone:
/// * This session: `is_verified()` is a constant true. matrix-sdk-crypto marks
///   our own device `LocalTrust::Verified` when it creates it
///   (`machine/mod.rs`), so it would badge an unverified session green.
///   matrix-sdk's own `Encryption::verification_state()` asks
///   `is_cross_signed_by_owner()` for this device, and so does this.
/// * Any other session: `is_cross_signed_by_owner()` only says our
///   self-signing key signed it. When this session has not verified our own
///   identity the SDK does not trust that key, so it would badge a device the
///   SDK does not trust. `is_verified()` is the SDK's answer: locally trusted,
///   or cross-signed under an identity we verified. It also covers a device
///   verified by SAS without cross-signing, which the other flag misses.
pub(crate) fn session_row_trusted(
    is_current: bool,
    verified: bool,
    cross_signed: bool,
) -> bool {
    if is_current {
        cross_signed
    } else {
        verified
    }
}

/// Presentation-neutral states for the separate Sessions facts. `trusted` is
/// deliberately not derived from these; the badge keeps its own rule.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct SessionRowFacts {
    pub(crate) verification: &'static str,
    pub(crate) cross_signing: &'static str,
    pub(crate) policy_inclusion: &'static str,
}

const UNKNOWN: &str = "unknown";

/// Facts a Sessions row can show honestly without conflating local trust,
/// cross-signing, and the handle's effective strict policy.
///
/// `is_verified()` is a constant true for our own device, so the current
/// session's verification fact is the SDK's cross-signing trust predicate.
/// The non-strict AllDevices strategy does not apply the strict rule, so its
/// inclusion fact is `not_required`; IdentityBasedStrategy includes only a
/// cross-signing-trusted device.
pub(crate) fn session_row_facts(
    is_current: bool,
    has_crypto_identity: bool,
    verified: bool,
    cross_signed: bool,
    cross_signing_trusted: bool,
    strict_policy: bool,
) -> SessionRowFacts {
    if !has_crypto_identity {
        return SessionRowFacts {
            verification: UNKNOWN,
            cross_signing: UNKNOWN,
            policy_inclusion: UNKNOWN,
        };
    }
    let verified = if is_current { cross_signing_trusted } else { verified };
    SessionRowFacts {
        verification: if verified { "verified" } else { "unverified" },
        cross_signing: if cross_signed { "cross_signed" } else { "not_cross_signed" },
        policy_inclusion: if !strict_policy {
            "not_required"
        } else if cross_signing_trusted {
            "included"
        } else {
            "excluded"
        },
    }
}

/// True only when an `enable` error is known to precede every remote change,
/// so the interrupted-setup marker does not have to outlive it.
pub(crate) fn setup_failed_before_change(err: &RecoveryError) -> bool {
    matches!(err, RecoveryError::BackupExistsOnServer)
}

pub(crate) fn classify_recover_error(err: &RecoveryError) -> &'static str {
    match err {
        RecoveryError::SecretStorage(err) => classify_secret_storage_error(err),
        RecoveryError::Sdk(err) => classify_sdk_error(err),
        RecoveryError::BackupExistsOnServer => "failed",
    }
}

fn classify_secret_storage_error(err: &SecretStorageError) -> &'static str {
    match err {
        SecretStorageError::SecretStorageKey(decode) => match decode {
            DecodeError::Mac(_) => "recovery_key_wrong",
            DecodeError::Prefix(..)
            | DecodeError::Parity(..)
            | DecodeError::Base58(_)
            | DecodeError::Base64(_)
            | DecodeError::KeyLength(..) => "recovery_key_malformed",
            DecodeError::MacLength(..)
            | DecodeError::IvLength(..)
            | DecodeError::UnsupportedAlgorithm(_)
            | DecodeError::KdfIterationCount(_) => "secret_storage_unsupported",
        },
        SecretStorageError::MissingKeyInfo { .. } => "no_secret_storage",
        SecretStorageError::ImportError { error, .. } => match error {
            ImportError::Sdk(err) => classify_sdk_error(err),
            ImportError::Json(_) => "failed",
            ImportError::Key(_)
            | ImportError::MismatchedPublicKeys
            | ImportError::Decryption(_) => "secret_storage_mismatch",
        },
        SecretStorageError::Decryption(_)
        | SecretStorageError::InconsistentBackupDecryptionKey => "secret_storage_mismatch",
        // `maybe_enable_backups` returns this for ANY failure to read the
        // backup key from secret storage, a network failure included
        // (secret_store.rs:340-342), so it says nothing about a mismatch.
        SecretStorageError::MissingOrInvalidBackupDecryptionKey => "backup_key_unreadable",
        SecretStorageError::Sdk(err) => classify_sdk_error(err),
        SecretStorageError::Json(_)
        | SecretStorageError::Storage(_)
        | SecretStorageError::Verification(_) => "failed",
    }
}

fn classify_sdk_error(err: &matrix_sdk::Error) -> &'static str {
    match err {
        matrix_sdk::Error::Http(http) if http.as_client_api_error().is_some() => {
            "server_refused"
        }
        matrix_sdk::Error::Http(_) => "network",
        _ => "failed",
    }
}

/// Category for the start-failure event after a refused claim. `None` keeps
/// the operation silent because the lifecycle that started it is gone.
pub(crate) fn recover_claim_failure_category(
    error: &ClaimError,
    lifecycle_current: bool,
) -> Option<&'static str> {
    if !lifecycle_current {
        return None;
    }
    match error {
        ClaimError::Stale => None,
        ClaimError::Busy | ClaimError::Io(_) => Some("local_storage_unavailable"),
    }
}

/// Recover errors raised while parsing the key or reading secret storage,
/// before any secret is imported. Every other category may follow an import.
pub(crate) fn recover_failed_before_import(category: &str) -> bool {
    matches!(
        category,
        "recovery_key_wrong"
            | "recovery_key_malformed"
            | "no_secret_storage"
            | "secret_storage_unsupported"
    )
}

/// What a `recover()` that returned Ok actually restored. `Ok(())` alone
/// also covers a recovery that restored no message keys, which was reported
/// as "Recovery complete" (§6: never report a success that did nothing).
///
/// * `backup_usable`: `Backups::are_enabled()` afterwards, i.e. this session
///   holds the backup decryption key for the server's current backup and can
///   fetch room keys. False when the account has NO backup version on the
///   server as well as when secret storage holds no backup key: both restore
///   no history.
/// * `session_verified`: this session's own device is cross-signed by its
///   owner afterwards (`is_cross_signed_by_owner()`, what matrix-sdk's
///   `verification_state()` asks). `import_secrets()` signs this device when
///   secret storage held the self-signing key.
///
/// "ok_no_backup" is therefore "verified, but no history restored", for
/// either reason.
pub(crate) fn recover_outcome(backup_usable: bool, session_verified: bool) -> &'static str {
    match (backup_usable, session_verified) {
        (true, _) => "ok",
        (false, true) => "ok_no_backup",
        (false, false) => "nothing_restored",
    }
}

const SETUP_MARKER: &str = "recovery-setup-pending";
const MARKER_VERSION: u32 = 1;
const MAX_MARKER_BYTES: u64 = 16 * 1024;
const KEY_ACK_FILE: &str = "recovery-key-acknowledged";
const ACK_VERSION: u32 = 1;
const MAX_ACK_BYTES: u64 = 4 * 1024;

static SETUP_IN_FLIGHT: std::sync::Mutex<std::collections::BTreeSet<PathBuf>> =
    std::sync::Mutex::new(std::collections::BTreeSet::new());

// Serialises marker reads with the rename/remove calls that replace or delete
// the file, so a settlement cannot delete a newer attempt's marker.
static MARKER_IO: std::sync::Mutex<()> = std::sync::Mutex::new(());

fn marker_io() -> std::sync::MutexGuard<'static, ()> {
    MARKER_IO.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

static NEXT_ATTEMPT: AtomicU64 = AtomicU64::new(1);
static NEXT_TEMP: AtomicU64 = AtomicU64::new(1);

fn marker_path(store: &Path) -> Option<PathBuf> {
    (!store.as_os_str().is_empty()).then(|| store.join(SETUP_MARKER))
}

fn acknowledgement_path(store: &Path) -> Option<PathBuf> {
    (!store.as_os_str().is_empty()).then(|| store.join(KEY_ACK_FILE))
}

/// The key-minting routes a marker can describe.
/// `Unknown` denotes a legacy attempt.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub(crate) enum SetupAction {
    Enable,
    ResetKey,
    Recover,
    Unknown,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub(crate) enum SetupPhase {
    Prepared,
    MutationStarted,
    ResultKnown,
}

/// A public secret-storage key identifier. Never a recovery key or key bytes.
#[derive(Clone, Debug, PartialEq, Eq, Deserialize)]
#[serde(try_from = "String")]
pub(crate) struct SsssKeyId(String);

impl Serialize for SsssKeyId {
    fn serialize<S: serde::Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        serializer.serialize_str(&self.0)
    }
}

impl SsssKeyId {
    pub(crate) fn public(value: &str) -> Option<Self> {
        let ok = !value.is_empty()
            && value.len() <= 128
            && !value.chars().any(|c| c.is_whitespace() || c.is_control());
        ok.then(|| Self(value.to_owned()))
    }
}

impl TryFrom<String> for SsssKeyId {
    type Error = String;

    fn try_from(value: String) -> Result<Self, Self::Error> {
        Self::public(&value).ok_or_else(|| "not a public key identifier".to_owned())
    }
}

pub(crate) async fn verified_ssss_key_id(
    client: &matrix_sdk::Client,
    recovery_key: &str,
) -> Option<SsssKeyId> {
    use matrix_sdk::ruma::events::{
        secret_storage::key::SecretStorageKeyEventContent, EventContentFromType,
        GlobalAccountDataEventType,
    };
    use matrix_sdk_base::crypto::secret_storage::SecretStorageKey;

    tokio::time::timeout(crate::RECOVERY_FACTS_TIMEOUT, async {
        let id = crate::current_ssss_key_id(client).await?;
        let event_type = GlobalAccountDataEventType::SecretStorageKey(id.0.clone());
        let raw = client.account().fetch_account_data(event_type.clone()).await.ok()??;
        let metadata: serde_json::Value = serde_json::from_str(raw.json().get()).ok()?;
        // Opening a key without verification metadata cannot prove its identity.
        if metadata["algorithm"].as_str() != Some("m.secret_storage.v1.aes-hmac-sha2")
            || !metadata["iv"].as_str().is_some_and(|iv| !iv.is_empty())
            || !metadata["mac"].as_str().is_some_and(|mac| !mac.is_empty())
        {
            return None;
        }
        let content = SecretStorageKeyEventContent::from_parts(
            &event_type.to_string(), raw.json(),
        ).ok()?;
        let verified = SecretStorageKey::from_account_data(recovery_key, content).ok()?;
        (verified.key_id() == id.0.as_str()).then_some(id)
    })
    .await
    .ok()
    .flatten()
}

/// Fresh pre-state facts. `None` means the read failed or was not attempted,
/// and it is never turned into `false`; `facts_known` is set only when every
/// fact is present.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct RecoveryFacts {
    pub(crate) ssss_key_id: Option<SsssKeyId>,
    pub(crate) backup_exists: Option<bool>,
    pub(crate) backup_enabled_here: Option<bool>,
    pub(crate) own_cross_signed: Option<bool>,
    pub(crate) facts_known: bool,
}

impl RecoveryFacts {
    pub(crate) fn new(
        ssss_key_id: Option<SsssKeyId>,
        backup_exists: Option<bool>,
        backup_enabled_here: Option<bool>,
        own_cross_signed: Option<bool>,
    ) -> Self {
        let facts_known = backup_exists.is_some()
            && backup_enabled_here.is_some()
            && own_cross_signed.is_some();
        Self {
            ssss_key_id,
            backup_exists,
            backup_enabled_here,
            own_cross_signed,
            facts_known,
        }
    }

    pub(crate) fn unknown() -> Self {
        Self::new(None, None, None, None)
    }

    fn booleans_known(&self) -> bool {
        self.backup_exists.is_some()
            && self.backup_enabled_here.is_some()
            && self.own_cross_signed.is_some()
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct SetupRecord {
    pub(crate) v: u32,
    pub(crate) action: SetupAction,
    pub(crate) phase: SetupPhase,
    pub(crate) attempt: u64,
    pub(crate) pre: RecoveryFacts,
    pub(crate) post_key_id: Option<SsssKeyId>,
    pub(crate) started_ms: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum MarkerState {
    Absent,
    /// Legacy empty, truncated, malformed or otherwise untrusted: interrupted
    /// work whose shape this build cannot reconcile.
    Unknown,
    Recorded(SetupRecord),
}

/// The only durable saved-key fact: a schema version and the public SSSS key
/// identifier it acknowledges. Never a recovery key or key bytes.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
struct KeyAcknowledgement {
    v: u32,
    key_id: SsssKeyId,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum AckOutcome {
    Recorded,
    ReconciliationPending,
    KeyChanged,
    FactsUnavailable,
    StaleAttempt,
    Storage,
}

impl AckOutcome {
    pub(crate) fn recorded(self) -> bool {
        matches!(self, Self::Recorded | Self::ReconciliationPending)
    }

    pub(crate) fn category(self) -> &'static str {
        match self {
            Self::Recorded => "saved",
            Self::ReconciliationPending => "reconcile_required",
            Self::KeyChanged => "key_changed",
            Self::FactsUnavailable => "facts_unavailable",
            Self::StaleAttempt => "stale_attempt",
            Self::Storage => "local_storage",
        }
    }
}

/// Read the marker without trusting it: anything outside the versioned,
/// allow-listed schema is `Unknown`, never a successful baseline.
pub(crate) fn read_marker(store: &Path) -> MarkerState {
    let Some(path) = marker_path(store) else {
        return MarkerState::Absent;
    };
    let meta = match fs::metadata(&path) {
        Ok(meta) => meta,
        Err(err) if err.kind() == io::ErrorKind::NotFound => return MarkerState::Absent,
        Err(_) => return MarkerState::Unknown,
    };
    if !meta.is_file() || meta.len() > MAX_MARKER_BYTES {
        return MarkerState::Unknown;
    }
    let Ok(bytes) = fs::read(&path) else {
        return MarkerState::Unknown;
    };
    let Ok(text) = String::from_utf8(bytes) else {
        return MarkerState::Unknown;
    };
    decode_record(&text).map_or(MarkerState::Unknown, MarkerState::Recorded)
}

fn decode_record(text: &str) -> Option<SetupRecord> {
    let record: SetupRecord = serde_json::from_str(text).ok()?;
    let facts_consistent = !record.pre.facts_known || record.pre.booleans_known();
    (record.v == MARKER_VERSION && facts_consistent).then_some(record)
}

fn next_attempt(store: &Path) -> io::Result<u64> {
    let previous = match read_marker(store) {
        MarkerState::Recorded(record) => record.attempt,
        MarkerState::Absent | MarkerState::Unknown => 0,
    };
    let exhausted = || io::Error::other("setup attempt counter exhausted");
    let next = NEXT_ATTEMPT.load(Ordering::Relaxed)
        .max(previous.checked_add(1).ok_or_else(exhausted)?);
    NEXT_ATTEMPT.store(next.checked_add(1).ok_or_else(exhausted)?, Ordering::Relaxed);
    Ok(next)
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|elapsed| elapsed.as_millis().min(u128::from(u64::MAX)) as u64)
        .unwrap_or(0)
}

// Callers hold MARKER_IO across the attempt check and write.
fn write_record(path: &Path, record: &SetupRecord) -> io::Result<()> {
    write_json_atomic(path, record)
}

fn write_json_atomic<T: Serialize>(path: &Path, value: &T) -> io::Result<()> {
    let body = serde_json::to_vec(value)
        .map_err(|err| io::Error::new(io::ErrorKind::InvalidData, err))?;
    let parent = path
        .parent()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "marker has no directory"))?;
    #[cfg(test)]
    if take_injected_write_failure(parent) {
        return Err(io::Error::new(
            io::ErrorKind::Other,
            "injected write failure",
        ));
    }
    let name = path
        .file_name()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "marker has no name"))?;
    let mut leaf = std::ffi::OsString::from(".");
    leaf.push(name);
    leaf.push(format!(
        ".tmp-{}-{}",
        std::process::id(),
        NEXT_TEMP.fetch_add(1, Ordering::Relaxed)
    ));
    let tmp = parent.join(leaf);
    // A crash leftover would keep its old mode: OpenOptions::mode applies only
    // to a file it creates.
    let _ = fs::remove_file(&tmp);
    {
        let mut options = fs::OpenOptions::new();
        options.write(true).create_new(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            options.mode(0o600);
        }
        let mut file = options.open(&tmp)?;
        if let Err(err) = file.write_all(&body).and_then(|()| file.sync_all()) {
            drop(file);
            let _ = fs::remove_file(&tmp);
            return Err(err);
        }
    }
    #[cfg(test)]
    if take_replace_failure() {
        let _ = fs::remove_file(&tmp);
        return Err(io::Error::new(
            io::ErrorKind::Other,
            "injected replacement failure",
        ));
    }
    if let Err(err) = replace_file(&tmp, path) {
        let _ = fs::remove_file(&tmp);
        return Err(err);
    }
    sync_parent(path)
}

#[cfg(not(windows))]
fn replace_file(tmp: &Path, path: &Path) -> io::Result<()> {
    fs::rename(tmp, path)
}

#[cfg(windows)]
fn replace_file(tmp: &Path, path: &Path) -> io::Result<()> {
    use std::os::windows::ffi::OsStrExt;

    if !path.exists() {
        return fs::rename(tmp, path);
    }

    #[link(name = "kernel32")]
    extern "system" {
        fn ReplaceFileW(
            replaced: *const u16,
            replacement: *const u16,
            backup: *const u16,
            flags: u32,
            exclude: *mut core::ffi::c_void,
            reserved: *mut core::ffi::c_void,
        ) -> i32;
    }

    const REPLACEFILE_WRITE_THROUGH: u32 = 1;
    let wide = |value: &Path| -> Vec<u16> {
        value.as_os_str().encode_wide().chain(std::iter::once(0)).collect()
    };
    let target = wide(path);
    let source = wide(tmp);
    let replaced = unsafe {
        ReplaceFileW(
            target.as_ptr(),
            source.as_ptr(),
            std::ptr::null(),
            REPLACEFILE_WRITE_THROUGH,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
        )
    };
    if replaced == 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

fn sync_parent(path: &Path) -> io::Result<()> {
    #[cfg(unix)]
    if let Some(parent) = path.parent() {
        fs::File::open(parent)?.sync_all()?;
    }
    #[cfg(not(unix))]
    let _ = path;
    Ok(())
}

#[cfg(test)]
thread_local! {
    static REPLACE_FAILURE: std::cell::Cell<bool> = std::cell::Cell::new(false);
}

#[cfg(test)]
fn fail_next_replace() {
    REPLACE_FAILURE.with(|flag| flag.set(true));
}

#[cfg(test)]
fn take_replace_failure() -> bool {
    REPLACE_FAILURE.with(|flag| flag.replace(false))
}

#[cfg(test)]
static INJECTED_WRITE: std::sync::Mutex<Vec<(PathBuf, usize)>> =
    std::sync::Mutex::new(Vec::new());

/// Test seam: fail the `nth` `write_json_atomic` call made for this store.
#[cfg(test)]
pub(crate) fn fail_write_number(store: &Path, nth: usize) {
    assert!(nth >= 1, "fail_write_number needs a 1-based write index");
    INJECTED_WRITE.lock().unwrap().push((store.to_path_buf(), nth));
}

#[cfg(test)]
static INJECTED_RESULT_KNOWN: std::sync::Mutex<Vec<PathBuf>> =
    std::sync::Mutex::new(Vec::new());

/// Test seam: fail the next result-known marker write for this store.
#[cfg(test)]
pub(crate) fn fail_result_known_write(store: &Path) {
    INJECTED_RESULT_KNOWN.lock().unwrap().push(store.to_path_buf());
}

#[cfg(test)]
fn take_injected_result_known_failure(store: &Path) -> bool {
    let mut guard = INJECTED_RESULT_KNOWN.lock().unwrap();
    match guard.iter().position(|pending| pending == store) {
        Some(position) => {
            guard.remove(position);
            true
        }
        None => false,
    }
}

#[cfg(test)]
fn take_injected_write_failure(parent: &Path) -> bool {
    let mut guard = INJECTED_WRITE.lock().unwrap();
    let Some(position) = guard.iter().position(|(store, _)| store == parent) else {
        return false;
    };
    if guard[position].1 == 0 {
        return false;
    }
    guard[position].1 -= 1;
    if guard[position].1 == 0 {
        guard.remove(position);
        true
    } else {
        false
    }
}


#[derive(Debug)]
pub(crate) enum ClaimError {
    /// The lifecycle retired while the preflight was running; stay silent.
    Stale,
    /// Another attempt owns the marker or is already in flight; the lifecycle
    /// is still current, so the caller must settle the visible operation.
    Busy,
    Io(io::Error),
}

pub(crate) struct SetupMarker {
    store: PathBuf,
    record: SetupRecord,
    previous: MarkerState,
}

impl SetupMarker {
    /// Write the prepared record before any SDK call. `Err` leaves the old
    /// marker untouched and means the caller must not start a mutation.
    pub(crate) fn begin(
        store: &Path,
        action: SetupAction,
        pre: RecoveryFacts,
    ) -> io::Result<Self> {
        let expected = read_marker(store);
        Self::begin_claimed(store, action, pre, &expected, || true).map_err(|err| match err {
            ClaimError::Io(err) => err,
            ClaimError::Stale => io::Error::new(io::ErrorKind::Other, "marker changed"),
            ClaimError::Busy => io::Error::new(io::ErrorKind::Other, "marker busy"),
        })
    }

    /// Claim the marker only while `still_current` is true and the marker is
    /// still the snapshot taken before the preflight. The lifecycle check and
    /// the write share the marker lock, so a retired lifecycle or a newer
    /// attempt cannot lose its marker to this prepare.
    pub(crate) fn begin_claimed(
        store: &Path,
        action: SetupAction,
        pre: RecoveryFacts,
        expected: &MarkerState,
        still_current: impl FnOnce() -> bool,
    ) -> Result<Self, ClaimError> {
        let path = marker_path(store)
            .ok_or_else(|| ClaimError::Io(io::Error::new(
                io::ErrorKind::NotFound, "no account store",
            )))?;
        let _guard = marker_io();
        if !still_current() {
            return Err(ClaimError::Stale);
        }
        if setup_in_flight(store) || read_marker(store) != *expected {
            return Err(ClaimError::Busy);
        }
        let record = SetupRecord {
            v: MARKER_VERSION,
            action,
            phase: SetupPhase::Prepared,
            attempt: next_attempt(store).map_err(ClaimError::Io)?,
            pre,
            post_key_id: None,
            started_ms: now_ms(),
        };
        write_record(&path, &record).map_err(ClaimError::Io)?;
        if let Ok(mut running) = SETUP_IN_FLIGHT.lock() {
            running.insert(store.to_path_buf());
        }
        Ok(Self { store: store.to_path_buf(), record, previous: expected.clone() })
    }

    #[cfg(test)]
    pub(crate) fn start(store: &Path) -> Self {
        match Self::begin(store, SetupAction::Unknown, RecoveryFacts::unknown()) {
            Ok(marker) => marker,
            Err(_) => {
                if let Ok(mut running) = SETUP_IN_FLIGHT.lock() {
                    running.insert(store.to_path_buf());
                }
                Self {
                    store: store.to_path_buf(),
                    record: SetupRecord {
                        v: MARKER_VERSION,
                        action: SetupAction::Unknown,
                        phase: SetupPhase::Prepared,
                        attempt: 0,
                        pre: RecoveryFacts::unknown(),
                        post_key_id: None,
                        started_ms: 0,
                    },
                    previous: MarkerState::Unknown,
                }
            }
        }
    }

    /// Durably record that the SDK call which can create or rotate secrets is
    /// about to start. `Err` means the caller must not perform it.
    pub(crate) fn mutation_started(&mut self) -> io::Result<()> {
        self.advance(SetupPhase::MutationStarted, None)
    }

    /// Record the returned public key identity, never the secret itself.
    pub(crate) fn result_known(&mut self, post_key_id: Option<SsssKeyId>) -> io::Result<()> {
        self.advance(SetupPhase::ResultKnown, post_key_id)
    }

    /// A settled record is only advanced or cleared by the attempt that still
    /// owns it, never by a stale lookup or a newer operation.
    pub(crate) fn is_current(&self) -> bool {
        matches!(
            read_marker(&self.store),
            MarkerState::Recorded(current) if current.attempt == self.record.attempt
        )
    }

    pub(crate) fn result_known_if_owned(
        &mut self,
        post_key_id: Option<SsssKeyId>,
    ) -> io::Result<bool> {
        if !self.is_current() {
            return Ok(false);
        }
        self.advance(SetupPhase::ResultKnown, post_key_id)?;
        Ok(true)
    }

    pub(crate) fn begin_key_minting(store: &Path, action: SetupAction) -> io::Result<Self> {
        let mut marker = Self::begin(store, action, RecoveryFacts::unknown())?;
        if let Err(err) = marker.mutation_started() {
            marker.finish_before_change();
            return Err(err);
        }
        Ok(marker)
    }

    pub(crate) fn key_returned(mut self) -> u64 {
        if self.result_known(None).is_ok() {
            self.attempt()
        } else {
            0
        }
    }

    pub(crate) fn finish_before_change(self) {
        let Some(path) = marker_path(&self.store) else { return };
        let _guard = marker_io();
        if !self.is_current_attempt() {
            return;
        }
        match &self.previous {
            MarkerState::Absent => {
                if fs::remove_file(&path).is_ok() {
                    sync_parent(&path);
                }
            }
            MarkerState::Recorded(previous) => {
                let _ = write_record(&path, previous);
            }
            MarkerState::Unknown => {}
        }
    }

    fn is_current_attempt(&self) -> bool {
        matches!(read_marker(&self.store), MarkerState::Recorded(current)
            if current.attempt == self.record.attempt)
    }

    pub(crate) fn attempt(&self) -> u64 {
        self.record.attempt
    }

    pub(crate) fn phase(&self) -> SetupPhase {
        self.record.phase
    }

    fn advance(&mut self, phase: SetupPhase, post_key_id: Option<SsssKeyId>) -> io::Result<()> {
        let _guard = marker_io();
        let path = marker_path(&self.store)
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "no account store"))?;
        match read_marker(&self.store) {
            MarkerState::Recorded(current) if current.attempt == self.record.attempt => {}
            _ => {
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    "a newer attempt owns the marker",
                ))
            }
        }
        #[cfg(test)]
        if phase == SetupPhase::ResultKnown
            && take_injected_result_known_failure(&self.store)
        {
            return Err(io::Error::new(
                io::ErrorKind::Other,
                "injected result-known write failure",
            ));
        }
        let mut next = self.record.clone();
        next.phase = phase;
        if post_key_id.is_some() {
            next.post_key_id = post_key_id;
        }
        write_record(&path, &next)?;
        self.record = next;
        Ok(())
    }

    pub(crate) fn finish(self) {
        let Some(path) = marker_path(&self.store) else {
            return;
        };
        let _guard = marker_io();
        if let MarkerState::Recorded(current) = read_marker(&self.store) {
            if current.attempt == self.record.attempt {
                let _ = fs::remove_file(path);
            }
        }
    }

    /// Clear the marker only when the caller can prove no remote change needs
    /// reconciliation. A minted key is not such proof: the user may never have
    /// saved it, so the record stays reportable until acknowledgement.
    pub(crate) fn finish_on(self, clear: bool) {
        if clear {
            self.finish();
        }
    }
}

impl Drop for SetupMarker {
    fn drop(&mut self) {
        if let Ok(mut running) = SETUP_IN_FLIGHT.lock() {
            running.remove(&self.store);
        }
    }
}

static SETUP_REPORTED: std::sync::Mutex<std::collections::BTreeMap<PathBuf, (u64, u64, u64)>> =
    std::sync::Mutex::new(std::collections::BTreeMap::new());

static NEXT_BRIDGE_ID: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);

pub(crate) fn next_bridge_id() -> u64 {
    NEXT_BRIDGE_ID.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
}

pub(crate) fn interrupted_setup_to_report(store: &Path, bridge: u64, lifecycle: u64) -> bool {
    if marker_path(store).is_none() {
        return false;
    }
    let _guard = marker_io();
    if setup_in_flight(store) {
        return false;
    }
    let marker = read_marker(store);
    if matches!(marker, MarkerState::Absent) {
        return false;
    }
    let attempt = marker_attempt(&marker);
    let Ok(mut reported) = SETUP_REPORTED.lock() else {
        return true;
    };
    if reported.get(store) == Some(&(bridge, lifecycle, attempt)) {
        return false;
    }
    reported.insert(store.to_path_buf(), (bridge, lifecycle, attempt));
    true
}

fn is_returned_key(record: &SetupRecord) -> bool {
    record.phase == SetupPhase::ResultKnown
        && matches!(record.action, SetupAction::Enable | SetupAction::ResetKey)
}

pub(crate) fn pending_saved_recovery_key(store: &Path) -> u64 {
    let _guard = marker_io();
    pending_saved_recovery_key_locked(store)
}

fn pending_saved_recovery_key_locked(store: &Path) -> u64 {
    match read_marker(store) {
        MarkerState::Recorded(record) if is_returned_key(&record) => record.attempt,
        _ => 0,
    }
}

pub(crate) fn acknowledge_saved_recovery_key(store: &Path, attempt: u64) -> bool {
    let _guard = marker_io();
    if attempt == 0 || setup_in_flight(store)
        || pending_saved_recovery_key_locked(store) != attempt
    {
        return false;
    }
    let Some(path) = marker_path(store) else { return false };
    if fs::remove_file(&path).is_err() {
        return false;
    }
    sync_parent(&path);
    if let Ok(mut reported) = SETUP_REPORTED.lock() {
        reported.remove(store);
    }
    true
}

pub(crate) fn acknowledge_interrupted_setup(_store: &Path) {
    // Showing the prompt is not acknowledgement; only an explicit saved-key
    // record or a reconciliation settlement may remove the marker.
}

/// Clear a completed attempt only when reconciliation positively matched its
/// identity; any other attempt, phase or legacy marker stays untouched.
pub(crate) fn acknowledge_reconciled_attempt(store: &Path, attempt: u64) -> bool {
    let _guard = marker_io();
    if !matches!(
        read_marker(store),
        MarkerState::Recorded(record)
            if record.attempt == attempt && record.phase == SetupPhase::ResultKnown
    ) {
        return false;
    }
    if let Some(path) = marker_path(store) {
        if fs::remove_file(path).is_err() {
            return false;
        }
    }
    if let Ok(mut reported) = SETUP_REPORTED.lock() {
        reported.remove(store);
    }
    true
}

/// The account lifecycle and marker attempt a fact snapshot belongs to.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct FactsIdentity {
    pub(crate) lifecycle: u64,
    pub(crate) attempt: u64,
}

pub(crate) const FRESH_FACTS_DEADLINE: Duration = Duration::from_secs(10);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum FactsFailure {
    Timeout,
    /// A read failed; the missing fact stays unknown and is never `false`.
    Read,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct FreshFacts {
    pub(crate) identity: FactsIdentity,
    pub(crate) facts: RecoveryFacts,
    pub(crate) failure: Option<FactsFailure>,
}

impl FreshFacts {
    pub(crate) fn complete(&self) -> bool {
        self.failure.is_none() && self.facts.facts_known
    }
}

/// The read-only SDK calls reconciliation may make. A failed read is `Err`,
/// never a fabricated `false`.
pub(crate) trait RecoveryFactsSource {
    fn backup_exists_on_server(&self) -> impl Future<Output = Result<bool, ()>> + Send;
    fn backup_enabled_here(&self) -> impl Future<Output = bool> + Send;
    fn own_cross_signed(&self) -> impl Future<Output = Result<bool, ()>> + Send;
    fn ssss_key_id(&self) -> impl Future<Output = Result<Option<SsssKeyId>, ()>> + Send;
}

impl RecoveryFactsSource for matrix_sdk::Client {
    fn backup_exists_on_server(&self) -> impl Future<Output = Result<bool, ()>> + Send {
        async move {
            self.encryption()
                .backups()
                .fetch_exists_on_server()
                .await
                .map_err(|_| ())
        }
    }

    fn backup_enabled_here(&self) -> impl Future<Output = bool> + Send {
        async move { self.encryption().backups().are_enabled().await }
    }

    fn own_cross_signed(&self) -> impl Future<Output = Result<bool, ()>> + Send {
        async move {
            self.encryption()
                .get_own_device()
                .await
                .map_err(|_| ())?
                .map(|device| device.is_cross_signed_by_owner())
                .ok_or(())
        }
    }

    fn ssss_key_id(&self) -> impl Future<Output = Result<Option<SsssKeyId>, ()>> + Send {
        async move {
            let raw = self
                .encryption()
                .secret_storage()
                .fetch_default_key_id()
                .await
                .map_err(|_| ())?;
            match raw {
                None => Ok(None),
                Some(raw) => {
                    let content = raw.deserialize().map_err(|_| ())?;
                    SsssKeyId::public(content.key_id.as_str()).map(Some).ok_or(())
                }
            }
        }
    }
}

/// Read the fresh facts under the caller's deadline. Only queries: no recovery
/// mutation is started or repaired here.
pub(crate) async fn collect_fresh_facts<S>(
    source: &S,
    identity: FactsIdentity,
    deadline: Duration,
) -> FreshFacts
where
    S: RecoveryFactsSource + Sync,
{
    collect_fresh_facts_until(source, identity, tokio::time::sleep(deadline)).await
}

async fn collect_fresh_facts_until<S, T>(
    source: &S,
    identity: FactsIdentity,
    deadline: T,
) -> FreshFacts
where
    S: RecoveryFactsSource + Sync,
    T: Future<Output = ()>,
{
    tokio::select! {
        facts = read_fresh_facts(source, identity) => facts,
        _ = deadline => FreshFacts {
            identity,
            facts: RecoveryFacts::unknown(),
            failure: Some(FactsFailure::Timeout),
        },
    }
}

async fn read_fresh_facts<S>(source: &S, identity: FactsIdentity) -> FreshFacts
where
    S: RecoveryFactsSource + Sync,
{
    let (backup_exists, backup_enabled_here, own_cross_signed, ssss_key_id) = tokio::join!(
        source.backup_exists_on_server(),
        source.backup_enabled_here(),
        source.own_cross_signed(),
        source.ssss_key_id(),
    );
    let mut failure = None;
    let backup_exists = match backup_exists {
        Ok(exists) => Some(exists),
        Err(()) => {
            failure = Some(FactsFailure::Read);
            None
        }
    };
    let own_cross_signed = match own_cross_signed {
        Ok(cross_signed) => Some(cross_signed),
        Err(()) => {
            failure = Some(FactsFailure::Read);
            None
        }
    };
    let ssss_key_id = match ssss_key_id {
        Ok(key_id) => key_id,
        Err(()) => {
            failure = Some(FactsFailure::Read);
            None
        }
    };
    FreshFacts {
        identity,
        facts: RecoveryFacts::new(
            ssss_key_id,
            backup_exists,
            Some(backup_enabled_here),
            own_cross_signed,
        ),
        failure,
    }
}

pub(crate) fn marker_attempt(marker: &MarkerState) -> u64 {
    match marker {
        MarkerState::Recorded(record) => record.attempt,
        MarkerState::Absent | MarkerState::Unknown => 0,
    }
}

pub(crate) fn marker_action(marker: &MarkerState) -> Option<SetupAction> {
    match marker {
        MarkerState::Recorded(record) => Some(record.action),
        MarkerState::Absent | MarkerState::Unknown => None,
    }
}

pub(crate) fn setup_in_flight(store: &Path) -> bool {
    SETUP_IN_FLIGHT
        .lock()
        .map(|running| running.contains(store))
        .unwrap_or(true)
}

/// Snapshot identity for a fact read that the caller will reconcile later.
pub(crate) fn marker_identity(store: &Path, lifecycle: u64) -> FactsIdentity {
    FactsIdentity { lifecycle, attempt: marker_attempt(&read_marker(store)) }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum RecoveryReconciliation {
    Unknown,
    NoChange,
    ReconcileRequired,
    KeyNotAcknowledged,
    Reconciled,
    RecoveryPartlyApplied,
}

impl RecoveryReconciliation {
    /// Only proven never-started work or a confirmed postcondition may clear
    /// the durable attempt marker.
    pub(crate) fn clears_marker(self) -> bool {
        matches!(self, Self::NoChange | Self::Reconciled)
    }
}

#[derive(Clone, Copy)]
pub(crate) struct ReconcileInputs<'a> {
    pub(crate) marker: &'a MarkerState,
    pub(crate) fresh: &'a FreshFacts,
    pub(crate) acknowledged: Option<&'a SsssKeyId>,
    pub(crate) current: FactsIdentity,
    pub(crate) operation_in_flight: bool,
}

fn facts_healthy(facts: &RecoveryFacts) -> bool {
    facts.backup_exists == Some(true)
        && facts.backup_enabled_here == Some(true)
        && facts.own_cross_signed == Some(true)
}

fn facts_match_pre(record: &SetupRecord, facts: &RecoveryFacts) -> bool {
    record.pre.ssss_key_id.as_ref() == facts.ssss_key_id.as_ref()
        && record.pre.backup_exists == facts.backup_exists
        && record.pre.backup_enabled_here == facts.backup_enabled_here
        && record.pre.own_cross_signed == facts.own_cross_signed
}

fn key_acknowledged(
    acknowledged: Option<&SsssKeyId>,
    current: Option<&SsssKeyId>,
) -> bool {
    matches!(
        (acknowledged, current),
        (Some(acknowledged), Some(current)) if acknowledged == current
    )
}

fn key_mismatch(acknowledged: Option<&SsssKeyId>, current: Option<&SsssKeyId>) -> bool {
    match (acknowledged, current) {
        (Some(acknowledged), Some(current)) => acknowledged != current,
        (Some(_), None) | (None, Some(_)) => true,
        (None, None) => false,
    }
}

pub(crate) fn reconcile(input: ReconcileInputs<'_>) -> RecoveryReconciliation {
    use RecoveryReconciliation::*;

    if input.fresh.identity != input.current
        || input.operation_in_flight
        || !input.fresh.complete()
    {
        return Unknown;
    }
    let facts = &input.fresh.facts;
    let current_key = facts.ssss_key_id.as_ref();
    let acknowledged = key_acknowledged(input.acknowledged, current_key);
    let healthy = facts_healthy(facts);

    let record = match input.marker {
        MarkerState::Unknown => return Unknown,
        MarkerState::Absent => {
            return if key_mismatch(input.acknowledged, current_key) {
                KeyNotAcknowledged
            } else if healthy && acknowledged {
                Reconciled
            } else {
                ReconcileRequired
            };
        }
        MarkerState::Recorded(record) => record,
    };

    if record.phase == SetupPhase::Prepared {
        return NoChange;
    }
    if key_mismatch(input.acknowledged, current_key) {
        return KeyNotAcknowledged;
    }
    if record.action == SetupAction::Recover {
        return match record.phase {
            SetupPhase::MutationStarted if facts_match_pre(record, facts) => {
                // Matching the baseline does not prove this attempt imported
                // anything, so it cannot clear the marker.
                ReconcileRequired
            }
            SetupPhase::MutationStarted => RecoveryPartlyApplied,
            SetupPhase::ResultKnown if record.post_key_id.is_some() => Unknown,
            SetupPhase::ResultKnown => {
                if healthy && acknowledged {
                    Reconciled
                } else {
                    RecoveryPartlyApplied
                }
            }
            SetupPhase::Prepared => NoChange,
        };
    }
    if record.phase == SetupPhase::ResultKnown {
        return match record.action {
            SetupAction::Enable | SetupAction::ResetKey => {
                match (record.post_key_id.as_ref(), current_key) {
                    (Some(post), Some(current)) if post == current => {
                        if healthy && acknowledged {
                            Reconciled
                        } else {
                            RecoveryPartlyApplied
                        }
                    }
                    (Some(_), _) => Unknown,
                    (None, _) => ReconcileRequired,
                }
            }
            // Without the action the recorded postcondition cannot be read.
            SetupAction::Unknown => ReconcileRequired,
            SetupAction::Recover => ReconcileRequired,
        };
    }
    if record.phase == SetupPhase::MutationStarted && facts_match_pre(record, facts) {
        // Matching public IDs after a mutation started cannot prove the server
        // was untouched: a partial import or rotation may have completed.
        return ReconcileRequired;
    }
    ReconcileRequired
}

/// Reconcile a snapshot without changing the marker. The attempt is read again
/// so a newer attempt (or a removed one) makes the snapshot stale.
pub(crate) fn reconcile_stored(
    store: &Path,
    fresh: &FreshFacts,
    acknowledged: Option<&SsssKeyId>,
    lifecycle: u64,
) -> RecoveryReconciliation {
    let marker = read_marker(store);
    let current = FactsIdentity {
        lifecycle,
        attempt: marker_attempt(&marker),
    };
    reconcile(ReconcileInputs {
        marker: &marker,
        fresh,
        acknowledged,
        current,
        operation_in_flight: setup_in_flight(store),
    })
}

/// The restart verdict for an interrupted restore. The key the user entered is
/// not a saved-key acknowledgement, so only the observed postcondition decides.
pub(crate) fn recover_reconciliation(
    marker: &MarkerState,
    fresh: &FreshFacts,
    current: FactsIdentity,
    operation_in_flight: bool,
) -> RecoveryReconciliation {
    use RecoveryReconciliation::*;
    if fresh.identity != current || operation_in_flight || !fresh.complete() {
        return Unknown;
    }
    let record = match marker {
        MarkerState::Unknown => return Unknown,
        MarkerState::Absent => return NoChange,
        MarkerState::Recorded(record) if record.action == SetupAction::Recover => record,
        MarkerState::Recorded(_) => return NoChange,
    };
    if record.phase == SetupPhase::Prepared {
        return NoChange;
    }
    if facts_healthy(&fresh.facts) {
        Reconciled
    } else {
        RecoveryPartlyApplied
    }
}

pub(crate) fn reconcile_recover_stored(
    store: &Path,
    fresh: &FreshFacts,
    lifecycle: u64,
) -> RecoveryReconciliation {
    let marker = read_marker(store);
    let current = FactsIdentity { lifecycle, attempt: marker_attempt(&marker) };
    recover_reconciliation(&marker, fresh, current, setup_in_flight(store))
}

/// Machine token for the restart notice. `state` is one allow-listed verdict
/// name and the three flags are public booleans only (`?` = unread).
pub(crate) fn recovery_notice_state(
    state: RecoveryReconciliation,
    facts: &RecoveryFacts,
) -> String {
    let verdict = match state {
        RecoveryReconciliation::Unknown => "unknown",
        RecoveryReconciliation::NoChange => "no_change",
        RecoveryReconciliation::ReconcileRequired => "needs_retry",
        RecoveryReconciliation::KeyNotAcknowledged => "key_not_acknowledged",
        RecoveryReconciliation::Reconciled => "reconciled",
        RecoveryReconciliation::RecoveryPartlyApplied => "partly_applied",
    };
    let flag = |value: Option<bool>| match value {
        Some(true) => '1',
        Some(false) => '0',
        None => '?',
    };
    format!(
        "recovery_reconcile:{verdict}:{}:{}:{}",
        flag(facts.own_cross_signed),
        flag(facts.backup_enabled_here),
        flag(facts.backup_exists)
    )
}

/// Remove the attempt marker only for a verdict that proves this attempt has
/// nothing left to reconcile, and only while it is still the same attempt.
pub(crate) fn settle_marker(
    store: &Path,
    expected: FactsIdentity,
    current_lifecycle: u64,
    state: RecoveryReconciliation,
) -> bool {
    if !state.clears_marker() {
        return false;
    }
    let Some(path) = marker_path(store) else {
        return false;
    };
    let _guard = marker_io();
    if expected.lifecycle != current_lifecycle || setup_in_flight(store) {
        return false;
    }
    match read_marker(store) {
        MarkerState::Recorded(record) if record.attempt == expected.attempt => {}
        _ => return false,
    }
    if fs::remove_file(&path).is_err() {
        return false;
    }
    if let Ok(mut reported) = SETUP_REPORTED.lock() {
        reported.remove(store);
    }
    true
}

/// The public SSSS key ID the user last confirmed saving, if the record is
/// present and inside the allow-listed schema. A corrupt record is not saved.
pub(crate) fn acknowledged_key(store: &Path) -> Option<SsssKeyId> {
    let path = acknowledgement_path(store)?;
    let meta = fs::metadata(&path).ok()?;
    if !meta.is_file() || meta.len() > MAX_ACK_BYTES {
        return None;
    }
    let text = String::from_utf8(fs::read(&path).ok()?).ok()?;
    let record: KeyAcknowledgement = serde_json::from_str(&text).ok()?;
    (record.v == ACK_VERSION).then_some(record.key_id)
}

/// Persist the acknowledgement only after `current` and `expected` name the
/// same key and the attempt captured before confirmation is still the marker's
/// attempt. The marker is cleared only when it belongs to that key.
pub(crate) fn record_key_acknowledgement(
    store: &Path,
    expected: &SsssKeyId,
    current: Option<&SsssKeyId>,
    attempt_at_dispatch: Option<u64>,
) -> AckOutcome {
    let _guard = marker_io();
    let Some(current) = current else {
        return AckOutcome::FactsUnavailable;
    };
    if current != expected {
        return AckOutcome::KeyChanged;
    }
    let marker = read_marker(store);
    let own = match &marker {
        MarkerState::Recorded(record) => {
            if attempt_at_dispatch != Some(record.attempt) {
                return AckOutcome::StaleAttempt;
            }
            Some(record)
        }
        MarkerState::Absent | MarkerState::Unknown => {
            if attempt_at_dispatch.is_some() {
                return AckOutcome::StaleAttempt;
            }
            None
        }
    };
    let Some(path) = acknowledgement_path(store) else {
        return AckOutcome::Storage;
    };
    let record = KeyAcknowledgement { v: ACK_VERSION, key_id: expected.clone() };
    if write_json_atomic(&path, &record).is_err() {
        return AckOutcome::Storage;
    }
    let mut reconciliation_pending = matches!(&marker, MarkerState::Unknown);
    if let Some(marker) = own {
        let same_key = marker.phase == SetupPhase::ResultKnown
            && marker.post_key_id.as_ref() == Some(expected);
        if same_key {
            let Some(path) = marker_path(store) else {
                return AckOutcome::ReconciliationPending;
            };
            if fs::remove_file(path).is_err() {
                return AckOutcome::ReconciliationPending;
            }
            if let Ok(mut reported) = SETUP_REPORTED.lock() {
                reported.remove(store);
            }
        } else {
            reconciliation_pending = true;
        }
    }
    if reconciliation_pending {
        AckOutcome::ReconciliationPending
    } else {
        AckOutcome::Recorded
    }
}

/// Read-only recovery facts for the crypto-health projection. No public key
/// identifier is included, so the UI cannot leak one.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct RecoveryHealth {
    pub(crate) reconciliation: RecoveryReconciliation,
    pub(crate) facts_known: bool,
    pub(crate) key_known: bool,
    pub(crate) backup_exists_known: bool,
    pub(crate) backup_enabled_known: bool,
    pub(crate) own_cross_signed_known: bool,
    pub(crate) key_acknowledged: Option<bool>,
}

impl RecoveryHealth {
    fn unknown() -> Self {
        Self {
            reconciliation: RecoveryReconciliation::Unknown,
            facts_known: false,
            key_known: false,
            backup_exists_known: false,
            backup_enabled_known: false,
            own_cross_signed_known: false,
            key_acknowledged: None,
        }
    }
}

fn snapshot_is_stale(store: &Path, fresh: &FreshFacts, lifecycle: u64) -> bool {
    fresh.failure.is_some()
        || fresh.identity != marker_identity(store, lifecycle)
        || setup_in_flight(store)
}

/// Project reconciliation and acknowledgement without writing the marker or
/// the acknowledgement record. A stale snapshot can never read as healthy.
pub(crate) fn project_recovery_health(
    store: &Path,
    fresh: &FreshFacts,
    acknowledged: Option<&SsssKeyId>,
    lifecycle: u64,
) -> RecoveryHealth {
    if snapshot_is_stale(store, fresh, lifecycle) {
        return RecoveryHealth::unknown();
    }
    let facts = &fresh.facts;
    let key_acknowledged = match (acknowledged, facts.ssss_key_id.as_ref()) {
        (Some(acknowledged), Some(current)) => Some(acknowledged == current),
        (Some(_), None) | (None, Some(_)) => Some(false),
        (None, None) => None,
    };
    RecoveryHealth {
        reconciliation: reconcile_stored(store, fresh, acknowledged, lifecycle),
        facts_known: facts.facts_known,
        key_known: true,
        backup_exists_known: facts.backup_exists.is_some(),
        backup_enabled_known: facts.backup_enabled_here.is_some(),
        own_cross_signed_known: facts.own_cross_signed.is_some(),
        key_acknowledged,
    }
}

/// Collect and project the recovery facts used by the health snapshot. Only
/// SDK reads and file reads happen here.
pub(crate) async fn recovery_health<S>(
    store: &Path,
    source: &S,
    lifecycle: u64,
) -> RecoveryHealth
where
    S: RecoveryFactsSource + Sync,
{
    let identity = marker_identity(store, lifecycle);
    let fresh = collect_fresh_facts(source, identity, FRESH_FACTS_DEADLINE).await;
    let acknowledged = acknowledged_key(store);
    project_recovery_health(store, &fresh, acknowledged.as_ref(), lifecycle)
}

#[cfg(test)]
mod tests {

    use super::*;
    use matrix_sdk_base::crypto::secret_storage::SecretStorageKey;

    #[test]
    fn recovery_interruption_matrix_maps_each_fault_to_a_documented_outcome() {
        use RecoveryReconciliation::*;
        let identity = FactsIdentity { lifecycle: 4, attempt: 7 };
        let key_a = key_id("key-a");
        let healthy = facts(Some("key-a"), true, true, true);
        let unbacked = facts(Some("key-a"), true, false, true);

        struct Case {
            action: SetupAction,
            phase: SetupPhase,
            ack: Option<&'static str>,
            healthy: bool,
            expected: RecoveryReconciliation,
        }
        let cases = [
            Case {
                action: SetupAction::Enable,
                phase: SetupPhase::Prepared,
                ack: None,
                healthy: true,
                expected: NoChange,
            },
            Case {
                action: SetupAction::ResetKey,
                phase: SetupPhase::Prepared,
                ack: None,
                healthy: false,
                expected: NoChange,
            },
            Case {
                action: SetupAction::Enable,
                phase: SetupPhase::MutationStarted,
                ack: Some("key-a"),
                healthy: true,
                expected: ReconcileRequired,
            },
            Case {
                action: SetupAction::ResetKey,
                phase: SetupPhase::MutationStarted,
                ack: Some("key-a"),
                healthy: true,
                expected: ReconcileRequired,
            },
            Case {
                action: SetupAction::Enable,
                phase: SetupPhase::MutationStarted,
                ack: Some("key-b"),
                healthy: true,
                expected: KeyNotAcknowledged,
            },
            Case {
                action: SetupAction::Enable,
                phase: SetupPhase::ResultKnown,
                ack: None,
                healthy: true,
                expected: KeyNotAcknowledged,
            },
            Case {
                action: SetupAction::ResetKey,
                phase: SetupPhase::ResultKnown,
                ack: Some("key-a"),
                healthy: false,
                expected: RecoveryPartlyApplied,
            },
            Case {
                action: SetupAction::Enable,
                phase: SetupPhase::ResultKnown,
                ack: Some("key-a"),
                healthy: true,
                expected: Reconciled,
            },
            Case {
                action: SetupAction::Recover,
                phase: SetupPhase::MutationStarted,
                ack: Some("key-a"),
                healthy: true,
                expected: ReconcileRequired,
            },
            Case {
                action: SetupAction::Recover,
                phase: SetupPhase::MutationStarted,
                ack: Some("key-a"),
                healthy: false,
                expected: RecoveryPartlyApplied,
            },
        ];
        for case in cases {
            let pre = if case.phase == SetupPhase::Prepared {
                RecoveryFacts::unknown()
            } else {
                healthy.clone()
            };
            let marker = MarkerState::Recorded(setup_record(
                case.action,
                case.phase,
                pre,
                Some("key-a"),
            ));
            let found = snapshot(
                identity,
                if case.healthy { healthy.clone() } else { unbacked.clone() },
            );
            let ack = case.ack.map(key_id);
            let state = verdict(&marker, &found, ack.as_ref(), identity, false);
            assert_eq!(
                state,
                case.expected,
                "{:?} {:?} ack={:?} healthy={}",
                case.action,
                case.phase,
                case.ack,
                case.healthy
            );
            assert_eq!(
                state.clears_marker(),
                matches!(state, NoChange | Reconciled),
                "only a proven outcome may clear the marker"
            );
        }

        let good = snapshot(identity, healthy.clone());
        let prepared = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::Prepared,
            RecoveryFacts::unknown(),
            None,
        ));
        let unread = FreshFacts {
            identity,
            facts: RecoveryFacts::unknown(),
            failure: Some(FactsFailure::Read),
        };
        assert_eq!(
            verdict(&prepared, &unread, None, identity, false),
            Unknown,
            "a failed baseline read is never no-change"
        );
        assert_eq!(
            verdict(
                &prepared,
                &good,
                None,
                FactsIdentity { lifecycle: 5, attempt: 7 },
                false,
            ),
            Unknown,
            "a stale account lifecycle is unknown"
        );
        assert_eq!(
            verdict(
                &prepared,
                &good,
                None,
                FactsIdentity { lifecycle: 4, attempt: 8 },
                false,
            ),
            Unknown,
            "a conflicting attempt is unknown"
        );

        let store = test_store("matrix-marker");
        let marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let attempt = marker.attempt();
        drop(marker);
        let before = marker_bytes(&store);
        let started = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::MutationStarted,
            healthy.clone(),
            None,
        ));
        let state = verdict(&started, &good, Some(&key_a), identity, false);
        assert_eq!(state, ReconcileRequired);
        assert!(!settle_marker(
            &store,
            FactsIdentity { lifecycle: 4, attempt },
            4,
            state
        ));
        assert_eq!(
            marker_bytes(&store),
            before,
            "a mutation_started equality case must not clear the marker"
        );
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn recovery_interruption_ack_with_unknown_postcondition_keeps_the_marker() {
        let store = test_store("ack-unknown-postcondition");
        let key = key_id("key-a");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let attempt = marker.attempt();
        marker.mutation_started().unwrap();
        drop(marker);
        let before = marker_bytes(&store);

        fail_next_replace();
        assert_eq!(
            record_key_acknowledgement(&store, &key, Some(&key), Some(attempt)),
            AckOutcome::Storage
        );
        assert_eq!(acknowledged_key(&store), None, "a failed write saves nothing");
        assert_eq!(marker_bytes(&store), before, "a failed write keeps the marker");

        assert_eq!(
            record_key_acknowledgement(&store, &key, Some(&key), Some(attempt)),
            AckOutcome::ReconciliationPending
        );
        assert_eq!(acknowledged_key(&store), Some(key.clone()), "the saved key is durable");
        assert_eq!(
            marker_bytes(&store),
            before,
            "a mutation with an unknown postcondition must stay for reconciliation"
        );
        assert!(matches!(
            read_marker(&store),
            MarkerState::Recorded(record) if record.phase == SetupPhase::MutationStarted
        ));
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);

        let store = test_store("ack-known-postcondition");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let attempt = marker.attempt();
        marker.mutation_started().unwrap();
        marker.result_known(Some(key.clone())).unwrap();
        drop(marker);
        assert_eq!(
            record_key_acknowledgement(&store, &key, Some(&key), Some(attempt)),
            AckOutcome::Recorded
        );
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_sessions_row_is_trusted_by_the_sdk_predicate_that_fits_it() {
        assert!(session_row_trusted(true, true, true));
        assert!(!session_row_trusted(true, true, false));
        assert!(session_row_trusted(true, false, true));
        assert!(!session_row_trusted(true, false, false));
        assert!(session_row_trusted(false, true, true));
        assert!(
            session_row_trusted(false, true, false),
            "old: a device verified by SAS without cross-signing read Not verified"
        );
        assert!(
            !session_row_trusted(false, false, true),
            "old: a device signed by a key this session does not trust read Verified"
        );
        assert!(!session_row_trusted(false, false, false));
    }

    #[test]
    fn session_facts_separate_verification_from_strict_policy_inclusion() {
        // Current device: SDK local trust makes is_verified() a constant true,
        // so only the cross-signing predicate can establish verification.
        let current_unverified = session_row_facts(true, true, true, false, false, true);
        assert_eq!(current_unverified.verification, "unverified");
        assert_eq!(current_unverified.cross_signing, "not_cross_signed");
        assert_eq!(current_unverified.policy_inclusion, "excluded");
        assert!(!session_row_trusted(true, true, false), "the badge rule is unchanged");

        // Current device signed by its owner but under an identity this
        // session has not verified: still excluded by strict policy.
        let current_untrusted_identity = session_row_facts(true, true, true, true, false, true);
        assert_eq!(current_untrusted_identity.verification, "unverified");
        assert_eq!(current_untrusted_identity.cross_signing, "cross_signed");
        assert_eq!(current_untrusted_identity.policy_inclusion, "excluded");
        assert!(session_row_trusted(true, true, true), "the badge rule is unchanged");

        let current_trusted = session_row_facts(true, true, true, true, true, true);
        assert_eq!(current_trusted.verification, "verified");
        assert_eq!(current_trusted.cross_signing, "cross_signed");
        assert_eq!(current_trusted.policy_inclusion, "included");

        // Another device verified by SAS without cross-signing: verified, but
        // not included under strict cross-signing policy.
        let sas_only_strict = session_row_facts(false, true, true, false, false, true);
        assert_eq!(sas_only_strict.verification, "verified");
        assert_eq!(sas_only_strict.cross_signing, "not_cross_signed");
        assert_eq!(sas_only_strict.policy_inclusion, "excluded");
        assert!(session_row_trusted(false, true, false), "SAS-only stays verified");

        // The same row under the captured relaxed policy: still not
        // cross-signed, and strict eligibility is not required rather than
        // granted.
        let sas_only_relaxed = session_row_facts(false, true, true, false, false, false);
        assert_eq!(sas_only_relaxed.verification, "verified");
        assert_eq!(sas_only_relaxed.cross_signing, "not_cross_signed");
        assert_eq!(sas_only_relaxed.policy_inclusion, "not_required");

        let signed_untrusted = session_row_facts(false, true, false, true, false, true);
        assert_eq!(signed_untrusted.verification, "unverified");
        assert_eq!(signed_untrusted.cross_signing, "cross_signed");
        assert_eq!(signed_untrusted.policy_inclusion, "excluded");
        assert!(!session_row_trusted(false, false, true));

        let signed_trusted = session_row_facts(false, true, true, true, true, true);
        assert_eq!(signed_trusted.verification, "verified");
        assert_eq!(signed_trusted.cross_signing, "cross_signed");
        assert_eq!(signed_trusted.policy_inclusion, "included");

        let other_unverified = session_row_facts(false, true, false, false, false, true);
        assert_eq!(other_unverified.verification, "unverified");
        assert_eq!(other_unverified.cross_signing, "not_cross_signed");
        assert_eq!(other_unverified.policy_inclusion, "excluded");

        // A cross-signing-trusted device under the relaxed policy is still
        // not called strictly included; the rule is simply not required.
        let trusted_relaxed = session_row_facts(false, true, true, true, true, false);
        assert_eq!(trusted_relaxed.verification, "verified");
        assert_eq!(trusted_relaxed.cross_signing, "cross_signed");
        assert_eq!(trusted_relaxed.policy_inclusion, "not_required");

        // No crypto identity: the SDK cannot establish any of the facts.
        for is_current in [true, false] {
            let missing = session_row_facts(is_current, false, false, false, false, true);
            assert_eq!(missing.verification, "unknown");
            assert_eq!(missing.cross_signing, "unknown");
            assert_eq!(missing.policy_inclusion, "unknown");
        }
    }

    fn decode(input: &str, key: &SecretStorageKey) -> RecoveryError {
        let err = SecretStorageKey::from_account_data(input, key.event_content().clone())
            .err()
            .expect("the input must not open the store");
        RecoveryError::SecretStorage(SecretStorageError::SecretStorageKey(err))
    }

    #[test]
    fn a_wrong_recovery_key_is_named_as_wrong() {
        let account = SecretStorageKey::new();
        let other = SecretStorageKey::new();
        assert_eq!(
            classify_recover_error(&decode(&other.to_base58(), &account)),
            "recovery_key_wrong"
        );
    }

    #[test]
    fn a_mistyped_recovery_key_is_named_as_malformed() {
        let account = SecretStorageKey::new();
        let good = account.to_base58();
        let typo = good.replacen(|c: char| c.is_ascii_alphanumeric(), "0", 1);
        assert_eq!(classify_recover_error(&decode(&typo, &account)), "recovery_key_malformed");
        let short: String = good.chars().take(good.len() / 2).collect();
        assert_eq!(classify_recover_error(&decode(&short, &account)), "recovery_key_malformed");
        assert_eq!(
            classify_recover_error(&decode("correct horse battery staple", &account)),
            "recovery_key_malformed"
        );
    }

    #[test]
    fn an_account_without_secret_storage_says_so() {
        let err = RecoveryError::SecretStorage(SecretStorageError::MissingKeyInfo {
            key_id: None,
        });
        assert_eq!(classify_recover_error(&err), "no_secret_storage");
        let err = RecoveryError::SecretStorage(
            SecretStorageError::InconsistentBackupDecryptionKey,
        );
        assert_eq!(classify_recover_error(&err), "secret_storage_mismatch");
    }

    #[test]
    fn a_failure_wrapped_in_an_import_error_is_not_called_a_mismatch() {
        use matrix_sdk::ruma::events::secret::request::SecretName;
        let wrapped = |error: ImportError| {
            RecoveryError::SecretStorage(SecretStorageError::ImportError {
                name: SecretName::RecoveryKey,
                error,
            })
        };
        assert_eq!(
            classify_recover_error(&wrapped(ImportError::Sdk(
                matrix_sdk::Error::AuthenticationRequired
            ))),
            "failed"
        );
        let json = serde_json::from_str::<serde_json::Value>("{").unwrap_err();
        assert_eq!(classify_recover_error(&wrapped(ImportError::Json(json))), "failed");
        assert_eq!(
            classify_recover_error(&wrapped(ImportError::MismatchedPublicKeys)),
            "secret_storage_mismatch"
        );
        let unreadable = RecoveryError::SecretStorage(
            SecretStorageError::MissingOrInvalidBackupDecryptionKey,
        );
        assert_eq!(classify_recover_error(&unreadable), "backup_key_unreadable");
    }

    #[test]
    fn a_recovery_that_restored_nothing_does_not_report_ok() {
        assert_eq!(recover_outcome(true, true), "ok");
        assert_eq!(recover_outcome(true, false), "ok");
        assert_eq!(recover_outcome(false, true), "ok_no_backup");
        assert_eq!(recover_outcome(false, false), "nothing_restored");
    }

    #[test]
    fn saved_key_acknowledgement_is_durable_and_attempt_scoped() {
        let store = test_store("saved-key-ack");
        let other = test_store("saved-key-other-account");
        let marker = SetupMarker::begin_key_minting(&store, SetupAction::Enable).unwrap();
        let attempt = marker.key_returned();
        assert_ne!(attempt, 0);
        assert_eq!(pending_saved_recovery_key(&store), attempt);
        assert_eq!(pending_saved_recovery_key(&other), 0);
        assert!(!interrupted_setup_to_report(&store, next_bridge_id(), 1));
        acknowledge_interrupted_setup(&store);
        assert_eq!(pending_saved_recovery_key(&store), attempt);
        assert!(!acknowledge_saved_recovery_key(&other, attempt));
        assert!(!acknowledge_saved_recovery_key(&store, attempt + 1));
        assert_eq!(pending_saved_recovery_key(&store), attempt);

        let newer = SetupMarker::begin_key_minting(&store, SetupAction::ResetKey).unwrap();
        assert!(!acknowledge_saved_recovery_key(&store, attempt));
        let newer_attempt = newer.key_returned();
        assert_ne!(newer_attempt, attempt);
        assert!(!acknowledge_saved_recovery_key(&store, attempt));
        assert_eq!(pending_saved_recovery_key(&store), newer_attempt);
        assert!(acknowledge_saved_recovery_key(&store, newer_attempt));
        assert_eq!(pending_saved_recovery_key(&store), 0);
        assert_eq!(read_marker(&store), MarkerState::Absent);
        assert!(!acknowledge_saved_recovery_key(&store, newer_attempt));
        let _ = fs::remove_dir_all(store);
        let _ = fs::remove_dir_all(other);
    }

    #[test]
    fn saved_key_acknowledgement_survives_an_enable_that_changed_nothing() {
        let store = test_store("saved-key-no-change");
        let attempt = SetupMarker::begin_key_minting(&store, SetupAction::Enable)
            .unwrap().key_returned();
        SetupMarker::begin_key_minting(&store, SetupAction::Enable)
            .unwrap().finish_before_change();
        assert_eq!(pending_saved_recovery_key(&store), attempt);
        assert!(acknowledge_saved_recovery_key(&store, attempt));
        let _ = fs::remove_dir_all(store);
    }

    #[test]
    fn a_failed_setup_keeps_the_marker_and_a_successful_one_clears_it() {
        let dir = std::env::temp_dir().join(format!(
            "lightning-recovery-marker-outcome-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let store = dir.as_path();
        let bridge = next_bridge_id();

        start_marker(store).finish_on(false);
        assert!(
            interrupted_setup_to_report(store, bridge, 1),
            "an error after the key is minted must stay reportable"
        );
        acknowledge_interrupted_setup(store);

        start_marker(store).finish_on(true);
        assert!(
            !interrupted_setup_to_report(store, bridge, 2),
            "a completed setup must clear the marker"
        );
        assert!(setup_failed_before_change(&RecoveryError::BackupExistsOnServer));
        assert!(!setup_failed_before_change(&RecoveryError::Sdk(
            matrix_sdk::Error::AuthenticationRequired
        )));
        let _ = std::fs::remove_dir_all(&dir);
    }





    fn test_store(name: &str) -> PathBuf {
        static NEXT: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);
        let dir = std::env::temp_dir().join(format!(
            "lightning-recovery-{name}-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn marker_bytes(store: &Path) -> Vec<u8> {
        std::fs::read(store.join(SETUP_MARKER)).expect("marker file")
    }

    fn start_marker(store: &Path) -> SetupMarker {
        SetupMarker::begin(store, SetupAction::Enable, RecoveryFacts::unknown())
            .expect("marker written")
    }

    fn phase_on_disk(store: &Path) -> Option<SetupPhase> {
        match read_marker(store) {
            MarkerState::Recorded(record) => Some(record.phase),
            MarkerState::Absent | MarkerState::Unknown => None,
        }
    }

    fn valid_record() -> SetupRecord {
        SetupRecord {
            v: MARKER_VERSION,
            action: SetupAction::Enable,
            phase: SetupPhase::Prepared,
            attempt: 1,
            pre: RecoveryFacts::unknown(),
            post_key_id: None,
            started_ms: 0,
        }
    }

    #[test]
    fn a_started_setup_writes_a_versioned_prepared_record() {
        let store = test_store("versioned");
        let marker = start_marker(&store);
        let value: serde_json::Value = serde_json::from_slice(&marker_bytes(&store))
            .expect("the marker must be a JSON record, not an empty file");
        assert_eq!(value["v"], 1);
        assert_eq!(value["action"], "enable");
        assert_eq!(value["phase"], "prepared");
        assert!(value["attempt"].as_u64().unwrap() >= 1);
        assert_eq!(value["pre"]["facts_known"], false);
        assert_eq!(value["post_key_id"], serde_json::Value::Null);
        drop(marker);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[cfg(unix)]
    #[test]
    fn a_started_setup_writes_the_marker_private() {
        use std::os::unix::fs::PermissionsExt;
        let store = test_store("private");
        let marker = start_marker(&store);
        let mode = std::fs::metadata(store.join(SETUP_MARKER))
            .unwrap()
            .permissions()
            .mode();
        assert_eq!(mode & 0o077, 0, "group and others must not read the marker");
        drop(marker);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_marker_round_trips_the_versioned_record() {
        let store = test_store("round-trip");
        let key = SsssKeyId::public("public-key-id").unwrap();
        let facts = RecoveryFacts::new(Some(key), Some(true), Some(false), Some(true));
        let marker = SetupMarker::begin(&store, SetupAction::ResetKey, facts.clone()).unwrap();
        assert!(marker.attempt() >= 1);
        match read_marker(&store) {
            MarkerState::Recorded(record) => {
                assert_eq!(record.v, MARKER_VERSION);
                assert_eq!(record.action, SetupAction::ResetKey);
                assert_eq!(record.phase, SetupPhase::Prepared);
                assert_eq!(record.attempt, marker.attempt());
                assert_eq!(record.pre, facts);
                assert!(record.pre.facts_known);
                assert_eq!(record.post_key_id, None);
            }
            other => panic!("expected the record, got {other:?}"),
        }
        drop(marker);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn each_phase_is_on_disk_before_the_next_step() {
        let store = test_store("phases");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        assert_eq!(phase_on_disk(&store), Some(SetupPhase::Prepared));
        marker.mutation_started().unwrap();
        assert_eq!(phase_on_disk(&store), Some(SetupPhase::MutationStarted));
        let post = SsssKeyId::public("new-public-key-id").unwrap();
        marker.result_known(Some(post.clone())).unwrap();
        match read_marker(&store) {
            MarkerState::Recorded(record) => {
                assert_eq!(record.phase, SetupPhase::ResultKnown);
                assert_eq!(record.post_key_id, Some(post));
                assert_eq!(record.attempt, marker.attempt());
            }
            other => panic!("expected the record, got {other:?}"),
        }
        marker.finish();
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn attempt_ids_increase_across_attempts() {
        let store = test_store("attempts");
        let first =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let first_id = first.attempt();
        drop(first);
        let second =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let second_id = second.attempt();
        assert!(second_id > first_id);
        second.finish();
        let third =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        assert!(third.attempt() > second_id, "a deleted marker does not reset the discriminator");
        third.finish();
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn legacy_truncated_and_unknown_version_markers_stay_unknown() {
        let store = test_store("legacy");
        let path = store.join(SETUP_MARKER);
        let mut unknown_versions = valid_record();
        unknown_versions.v = 2;
        let mut unknown_fields: serde_json::Value =
            serde_json::to_value(valid_record()).unwrap();
        unknown_fields
            .as_object_mut()
            .unwrap()
            .insert("extra".to_owned(), true.into());
        let mut inconsistent: serde_json::Value =
            serde_json::to_value(valid_record()).unwrap();
        inconsistent["pre"]["facts_known"] = true.into();
        let mut bad_key: serde_json::Value =
            serde_json::to_value(valid_record()).unwrap();
        bad_key["pre"]["ssss_key_id"] = "has space".into();
        let cases = [
            Vec::new(),
            b"{\"v\":1,".to_vec(),
            b"not json".to_vec(),
            serde_json::to_vec(&unknown_versions).unwrap(),
            serde_json::to_vec(&unknown_fields).unwrap(),
            serde_json::to_vec(&inconsistent).unwrap(),
            serde_json::to_vec(&bad_key).unwrap(),
        ];
        for body in cases {
            std::fs::write(&path, &body).unwrap();
            assert_eq!(
                read_marker(&store),
                MarkerState::Unknown,
                "{}",
                String::from_utf8_lossy(&body)
            );
            assert!(
                interrupted_setup_to_report(&store, next_bridge_id(), 1),
                "an untrusted marker is still interrupted work"
            );
        }

        let marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        marker.finish();
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_failed_write_refuses_the_attempt_and_leaves_the_old_state_intact() {
        let store = test_store("write-failure");
        let path = store.join(SETUP_MARKER);
        std::fs::create_dir(&path).unwrap();
        std::fs::write(path.join("keep"), b"old state").unwrap();

        let refused = SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown());
        assert!(refused.is_err(), "a marker that cannot be replaced must refuse the attempt");
        assert!(path.is_dir());
        assert_eq!(std::fs::read(path.join("keep")).unwrap(), b"old state");
        assert!(matches!(read_marker(&store), MarkerState::Unknown));

        let missing = store.join("missing-store");
        assert!(
            SetupMarker::begin(&missing, SetupAction::Enable, RecoveryFacts::unknown()).is_err()
        );
        assert!(!missing.exists());

        let leftovers: Vec<String> = std::fs::read_dir(&store)
            .unwrap()
            .map(|entry| entry.unwrap().file_name().to_string_lossy().into_owned())
            .filter(|name| name != SETUP_MARKER && name != "missing-store")
            .collect();
        assert!(leftovers.is_empty(), "temporary files left behind: {leftovers:?}");
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_failed_phase_write_refuses_to_proceed_and_leaves_the_destination_intact() {
        let store = test_store("phase-failure");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let path = store.join(SETUP_MARKER);
        std::fs::remove_file(&path).unwrap();
        std::fs::create_dir(&path).unwrap();
        std::fs::write(path.join("keep"), b"old state").unwrap();

        assert!(marker.mutation_started().is_err());
        assert!(path.is_dir());
        assert_eq!(std::fs::read(path.join("keep")).unwrap(), b"old state");
        drop(marker);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_failed_atomic_replacement_keeps_the_previous_marker_bytes() {
        let store = test_store("replace-failure");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let before = marker_bytes(&store);
        fail_next_replace();
        assert!(marker.mutation_started().is_err());
        assert_eq!(marker_bytes(&store), before, "the previous marker must survive");
        assert!(matches!(
            read_marker(&store),
            MarkerState::Recorded(record) if record.phase == SetupPhase::Prepared
        ));
        let leftovers: Vec<String> = std::fs::read_dir(&store)
            .unwrap()
            .map(|entry| entry.unwrap().file_name().to_string_lossy().into_owned())
            .filter(|name| name != SETUP_MARKER)
            .collect();
        assert!(leftovers.is_empty(), "temporary files left behind: {leftovers:?}");
        marker.finish();
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn the_marker_schema_cannot_carry_secret_material() {
        let store = test_store("secret");
        let secret = "EsT s3cr3t RECOVERY key SENTINEL aBcD";
        assert!(
            SsssKeyId::public(secret).is_none(),
            "a recovery key is not a public key identifier"
        );
        let marker = SetupMarker::begin(
            &store,
            SetupAction::Enable,
            RecoveryFacts::new(
                SsssKeyId::public("public-key-id"),
                Some(true),
                Some(true),
                Some(true),
            ),
        )
        .unwrap();
        let text = String::from_utf8(marker_bytes(&store)).unwrap();
        assert!(!text.contains(secret));
        let value: serde_json::Value = serde_json::from_str(&text).unwrap();
        let mut keys: Vec<&str> =
            value.as_object().unwrap().keys().map(String::as_str).collect();
        keys.sort_unstable();
        assert_eq!(
            keys,
            ["action", "attempt", "phase", "post_key_id", "pre", "started_ms", "v"]
        );
        let mut pre_keys: Vec<&str> = value["pre"]
            .as_object()
            .unwrap()
            .keys()
            .map(String::as_str)
            .collect();
        pre_keys.sort_unstable();
        assert_eq!(
            pre_keys,
            [
                "backup_enabled_here",
                "backup_exists",
                "facts_known",
                "own_cross_signed",
                "ssss_key_id",
            ]
        );
        drop(marker);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn an_unwritable_marker_refuses_enable_before_any_sdk_write() {
        use matrix_sdk::test_utils::mocks::MatrixMockServer;
        use std::ffi::{CStr, CString};
        use std::time::{Duration, Instant};

        fn take(raw: *mut std::ffi::c_char) -> String {
            if raw.is_null() {
                return String::new();
            }
            let text = unsafe { CStr::from_ptr(raw) }.to_string_lossy().into_owned();
            unsafe { crate::mx_rust_free_cstring(raw) };
            text
        }

        let dir = std::env::temp_dir().join(format!(
            "lightning-recovery-action-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("recovery-setup-pending")).unwrap();
        let store = CString::new(dir.to_string_lossy().as_bytes()).unwrap();
        let handle = crate::mx_rust_create(store.as_ptr());
        assert!(!handle.is_null(), "bridge");
        let bridge = unsafe { crate::bridge(handle) }.expect("bridge");

        let server = bridge.runtime.block_on(MatrixMockServer::new());
        let client = bridge.runtime.block_on(async {
            let client = server
                .client_builder()
                .on_builder(|builder| {
                    builder.with_encryption_settings(crate::encryption_settings())
                })
                .build()
                .await;
            client.encryption().wait_for_e2ee_initialization_tasks().await;
            client
        });
        *bridge.client.lock().unwrap() = Some(client);
        std::thread::sleep(Duration::from_millis(200));
        let before = bridge
            .runtime
            .block_on(server.server().received_requests())
            .unwrap_or_default()
            .len();

        let action = CString::new("enable").unwrap();
        let refused = take(unsafe { crate::mx_rust_backup_action(handle, action.as_ptr(), 41) });
        assert!(refused.is_empty(), "dispatch failed: {refused}");

        let deadline = Instant::now() + Duration::from_secs(20);
        let mut result = None;
        while result.is_none() && Instant::now() < deadline {
            loop {
                let text = take(unsafe { crate::mx_rust_poll_event(handle) });
                if text.is_empty() {
                    break;
                }
                let event: serde_json::Value =
                    serde_json::from_str(&text).expect("polled event is JSON");
                if event["type"] == "backup_action_result" && event["op_id"] == 41 {
                    result = Some(event);
                    break;
                }
            }
            if result.is_none() {
                std::thread::sleep(Duration::from_millis(50));
            }
        }
        let result = result.expect("a refused action must report");
        assert_eq!(result["ok"], false);
        assert_eq!(result["category"], "local_storage");

        let requests = bridge
            .runtime
            .block_on(server.server().received_requests())
            .unwrap_or_default();
        let writes = requests
            .iter()
            .skip(before)
            .filter(|request| {
                let path = request.url.path();
                request.method.as_str() != "GET"
                    && (path.contains("m.secret_storage")
                        || path.contains("/room_keys/version"))
            })
            .count();
        assert_eq!(writes, 0, "a refused marker write reached the SDK");

        unsafe { crate::mx_rust_destroy(handle) };
        let _ = std::fs::remove_dir_all(&dir);
    }

    mod key_result_tests {
        use super::*;
        use matrix_sdk::{
            ruma::{
                device_id, user_id,
                events::{secret_storage::key::SecretStorageKeyEventContent, EventContentFromType},
            },
            test_utils::mocks::MatrixMockServer,
        };
        use serde_json::{json, Value};
        use std::{
            collections::BTreeMap,
            ffi::{c_char, c_void, CStr, CString},
            sync::{Arc, Mutex},
            time::{Duration, Instant},
        };

        const DEFAULT_KEY: &str = "m.secret_storage.default_key";

        #[derive(Clone, Copy, PartialEq, Eq)]
        enum Publication {
            Unchanged,
            Rotated,
            MissingMac,
            MissingIv,
        }

        struct TestBridge {
            handle: *mut c_void,
            store: PathBuf,
        }

        impl Drop for TestBridge {
            fn drop(&mut self) {
                unsafe { crate::mx_rust_destroy(self.handle) };
                let _ = fs::remove_dir_all(&self.store);
            }
        }

        fn take(raw: *mut c_char) -> String {
            if raw.is_null() {
                return String::new();
            }
            let text = unsafe { CStr::from_ptr(raw) }.to_string_lossy().into_owned();
            unsafe { crate::mx_rust_free_cstring(raw) };
            text
        }

        fn wait_for_result(handle: *mut c_void, op_id: u64) -> Value {
            let deadline = Instant::now() + Duration::from_secs(30);
            while Instant::now() < deadline {
                let text = take(unsafe { crate::mx_rust_poll_event(handle) });
                if text.is_empty() {
                    std::thread::sleep(Duration::from_millis(20));
                    continue;
                }
                let event: Value = serde_json::from_str(&text).expect("polled JSON");
                if event["type"] == "backup_action_result" && event["op_id"] == op_id {
                    return event;
                }
            }
            panic!("backup action {op_id} did not finish");
        }

        fn wait_for_secret_storage_upload(
            runtime: &Arc<tokio::runtime::Runtime>,
            server: &MatrixMockServer,
        ) {
            let deadline = Instant::now() + Duration::from_secs(30);
            while Instant::now() < deadline {
                let requests = runtime
                    .block_on(server.received_requests())
                    .unwrap_or_default();
                if requests.iter().any(|request| {
                    request.method.as_str() == "PUT"
                        && request.url.path().contains("/account_data/m.secret_storage.")
                }) {
                    return;
                }
                std::thread::sleep(Duration::from_millis(20));
            }
            panic!("the secret-storage upload never started");
        }

        fn assert_no_result_for(handle: *mut c_void, op_id: u64, window: Duration) {
            let deadline = Instant::now() + window;
            while Instant::now() < deadline {
                let text = take(unsafe { crate::mx_rust_poll_event(handle) });
                if !text.is_empty() {
                    let event: Value = serde_json::from_str(&text).unwrap();
                    assert!(
                        !(event["type"] == "backup_action_result" && event["op_id"] == op_id),
                        "a retired account must not receive a result: {event}"
                    );
                }
                std::thread::sleep(Duration::from_millis(20));
            }
        }

        fn key_event(id: &str) -> String {
            format!("m.secret_storage.key.{id}")
        }

        fn run_key_result(action: &str, publication: Publication, store_name: &str) {
            let user = user_id!("@alice:example.org");
            let cross_signing = crate::uia::cross_signing_kind_for_action(action).is_some();
            let replaces_key = matches!(action, "reset_key" | "reset_cross_signing");
            let mut initial_data = BTreeMap::new();
            if replaces_key {
                let previous = SecretStorageKey::new();
                initial_data.insert(DEFAULT_KEY.to_owned(), json!({"key": previous.key_id()}));
                initial_data.insert(key_event(previous.key_id()), json!(previous.event_content()));
            }
            let data = Arc::new(Mutex::new(initial_data));
            let created = Arc::new(Mutex::new(None::<(String, Value)>));
            let replacement = SecretStorageKey::new();
            let replacement_id = replacement.key_id().to_owned();
            let replacement_content = json!(replacement.event_content());

            let store = test_store(store_name);
            let store_arg = CString::new(store.to_string_lossy().as_bytes()).unwrap();
            let handle = crate::mx_rust_create(store_arg.as_ptr());
            assert!(!handle.is_null());
            let test = TestBridge { handle, store };
            let bridge = unsafe { crate::bridge(handle) }.expect("bridge");
            let server = bridge.runtime.block_on(MatrixMockServer::new());
            let client = bridge.runtime.block_on(async {
                server.mock_crypto_endpoints_preset().await;
                server.mock_room_keys_version().expect_any_access_token().none().mount().await;
                server.mock_add_room_keys_version().ok().mount().await;
                let created = Arc::clone(&created);
                let replacement_id = replacement_id.clone();
                server.mock_global_account_data(user, Arc::clone(&data), move |event_type, data| {
                    if event_type != DEFAULT_KEY {
                        return;
                    }
                    let id = data[DEFAULT_KEY]["key"].as_str().unwrap().to_owned();
                    let metadata = data[&key_event(&id)].clone();
                    *created.lock().unwrap() = Some((id.clone(), metadata));
                    match publication {
                        Publication::Unchanged => {}
                        Publication::Rotated => {
                            data.insert(key_event(&replacement_id), replacement_content.clone());
                            data.insert(DEFAULT_KEY.to_owned(), json!({"key": replacement_id}));
                        }
                        Publication::MissingMac | Publication::MissingIv => {
                            let field = if publication == Publication::MissingMac { "mac" } else { "iv" };
                            data.get_mut(&key_event(&id)).unwrap().as_object_mut().unwrap().remove(field);
                        }
                    }
                }).await;
                let client = server
                    .client_builder_for_crypto_end_to_end(user, device_id!("OWNER"))
                    .on_builder(|builder| builder.with_encryption_settings(crate::encryption_settings()))
                    .build()
                    .await;
                client.encryption().wait_for_e2ee_initialization_tasks().await;
                server.mock_sync().ok_and_run(&client, |_| {}).await;
                if action == "reset_cross_signing" {
                    client.encryption().bootstrap_cross_signing(None).await.expect("initial identity");
                }
                client
            });
            *bridge.client.lock().unwrap() = Some(client);

            let action_arg = CString::new(action).unwrap();
            let empty = CString::new("").unwrap();
            let started = take(unsafe {
                if cross_signing {
                    crate::mx_rust_cross_signing_action(
                        handle, action_arg.as_ptr(), empty.as_ptr(), u8::from(replaces_key), 41,
                    )
                } else {
                    crate::mx_rust_backup_action(handle, action_arg.as_ptr(), 41)
                }
            });
            assert!(started.is_empty(), "key-producing operation must start");
            let result = wait_for_result(handle, 41);
            assert_eq!(result["action"], action);
            assert!(result["ok"] == true, "key production failed: {}", result["category"]);
            let displayed = result["recovery_key"].as_str().expect("displayed recovery key");
            let (minted_id, minted_metadata) = created.lock().unwrap().take().expect("SDK created a key");
            let metadata = SecretStorageKeyEventContent::from_parts(
                &key_event(&minted_id), &serde_json::value::to_raw_value(&minted_metadata).unwrap(),
            ).unwrap();
            assert!(SecretStorageKey::from_account_data(displayed, metadata).is_ok(),
                    "the displayed secret must be the one the SDK created");
            assert_ne!(minted_id, replacement_id);
            let current = if publication == Publication::Rotated { &replacement_id } else { &minted_id };
            assert_eq!(data.lock().unwrap()[DEFAULT_KEY]["key"].as_str(), Some(current.as_str()));

            if publication == Publication::Unchanged && !cross_signing {
                let MarkerState::Recorded(record) = read_marker(&test.store) else {
                    panic!("a key-producing setup must retain its marker until acknowledgement");
                };
                assert_eq!(record.phase, SetupPhase::ResultKnown);
                assert_eq!(record.post_key_id, SsssKeyId::public(&minted_id));
            }

            let submitted = CString::new(result["key_id"].as_str().unwrap_or_default()).unwrap();
            let refusal = take(unsafe { crate::mx_rust_ack_recovery_key(handle, submitted.as_ptr(), 42) });
            let ack = refusal.is_empty().then(|| wait_for_result(handle, 42));
            if publication == Publication::Unchanged {
                assert_eq!(result["key_id"].as_str(), Some(minted_id.as_str()));
                assert!(ack.is_some_and(|event| event["ok"] == true));
                assert_eq!(acknowledged_key(&test.store), SsssKeyId::public(&minted_id));
                if !cross_signing {
                    assert!(matches!(read_marker(&test.store), MarkerState::Absent));
                }
            } else {
                assert_eq!(acknowledged_key(&test.store), None, "an unbound key must never be saved");
                assert!(result["key_id"].is_null());
                assert!(ack.is_none(), "an unavailable identity must be refused before dispatch");
                if !cross_signing {
                    let MarkerState::Recorded(record) = read_marker(&test.store) else {
                        panic!("an unacknowledged setup must retain its marker");
                    };
                    assert_eq!(record.phase, SetupPhase::ResultKnown);
                    assert_eq!(record.post_key_id, None);
                }
            }
        }

        #[test]
        fn enable_result_cannot_acknowledge_a_replacement_default() {
            run_key_result("enable", Publication::Rotated, "enable-result-rotation");
        }

        #[test]
        fn reset_key_result_cannot_acknowledge_a_replacement_default() {
            run_key_result("reset_key", Publication::Rotated, "reset-result-rotation");
        }

        #[test]
        fn cross_signing_setup_result_cannot_acknowledge_a_replacement_default() {
            run_key_result("setup_cross_signing", Publication::Rotated, "cross-signing-setup-rotation");
        }

        #[test]
        fn cross_signing_reset_result_cannot_acknowledge_a_replacement_default() {
            run_key_result("reset_cross_signing", Publication::Rotated, "cross-signing-reset-rotation");
        }

        #[test]
        fn a_key_result_without_verification_metadata_cannot_be_acknowledged() {
            run_key_result("reset_key", Publication::MissingMac, "result-no-mac");
            run_key_result("reset_key", Publication::MissingIv, "result-no-iv");
        }

        #[test]
        fn the_verified_key_result_can_be_acknowledged() {
            run_key_result("enable", Publication::Unchanged, "enable-result-verified");
            run_key_result("setup_cross_signing", Publication::Unchanged, "cross-signing-result-verified");
        }

        fn operation_bridge(
            store_name: &str,
        ) -> (TestBridge, MatrixMockServer, Arc<Mutex<BTreeMap<String, Value>>>) {
            let user = user_id!("@alice:example.org");
            let data: Arc<Mutex<BTreeMap<String, Value>>> =
                Arc::new(Mutex::new(BTreeMap::new()));
            let store = test_store(store_name);
            let store_arg = CString::new(store.to_string_lossy().as_bytes()).unwrap();
            let handle = crate::mx_rust_create(store_arg.as_ptr());
            assert!(!handle.is_null());
            let test = TestBridge { handle, store };
            let bridge = unsafe { crate::bridge(handle) }.expect("bridge");
            let server = bridge.runtime.block_on(MatrixMockServer::new());
            let client = bridge.runtime.block_on(async {
                server.mock_crypto_endpoints_preset().await;
                server.mock_room_keys_version().expect_any_access_token().none().mount().await;
                server.mock_add_room_keys_version().ok().mount().await;
                server.mock_global_account_data(user, Arc::clone(&data), |_, _| {}).await;
                let client = server
                    .client_builder_for_crypto_end_to_end(user, device_id!("OWNER"))
                    .on_builder(|builder| builder.with_encryption_settings(crate::encryption_settings()))
                    .build()
                    .await;
                client.encryption().wait_for_e2ee_initialization_tasks().await;
                server.mock_sync().ok_and_run(&client, |_| {}).await;
                client
            });
            *bridge.client.lock().unwrap() = Some(client);
            (test, server, data)
        }

        fn wait_for_recover_status(handle: *mut c_void) -> Vec<Value> {
            let deadline = Instant::now() + Duration::from_secs(30);
            let mut seen = Vec::new();
            while Instant::now() < deadline {
                let text = take(unsafe { crate::mx_rust_poll_event(handle) });
                if text.is_empty() {
                    std::thread::sleep(Duration::from_millis(20));
                    continue;
                }
                let event: Value = serde_json::from_str(&text).expect("polled JSON");
                if event["type"] != "key_backup_status" {
                    continue;
                }
                let terminal = matches!(
                    event["state"].as_str(),
                    Some("failed" | "ok" | "ok_no_backup" | "nothing_restored")
                );
                seen.push(event);
                if terminal {
                    return seen;
                }
            }
            panic!("recover did not finish: {seen:?}");
        }

        #[test]
        fn recovery_interruption_result_known_write_failure_keeps_the_started_marker() {
            let (test, _server, data) = operation_bridge("result-known-write-failure");
            crate::recovery::fail_result_known_write(&test.store);
            let action = CString::new("enable").unwrap();
            let started =
                take(unsafe { crate::mx_rust_backup_action(test.handle, action.as_ptr(), 41) });
            assert!(started.is_empty(), "the operation must start");
            let result = wait_for_result(test.handle, 41);
            assert_eq!(result["ok"], true);
            assert!(
                result["key_id"].is_null(),
                "a key whose result could not be recorded is not offered for saving"
            );
            assert!(!result["recovery_key"].as_str().unwrap_or_default().is_empty());
            let MarkerState::Recorded(record) = read_marker(&test.store) else {
                panic!("the started marker must survive a failed result write");
            };
            assert_eq!(record.phase, SetupPhase::MutationStarted);
            assert_eq!(record.post_key_id, None);
            assert_eq!(acknowledged_key(&test.store), None);
            assert!(
                data.lock().unwrap().contains_key(DEFAULT_KEY),
                "the SDK did mint the secret-storage key"
            );
        }

        #[test]
        fn recovery_interruption_ack_write_failure_keeps_the_saved_marker() {
            let (test, _server, _data) = operation_bridge("ack-write-failure");
            let action = CString::new("enable").unwrap();
            let started =
                take(unsafe { crate::mx_rust_backup_action(test.handle, action.as_ptr(), 41) });
            assert!(started.is_empty());
            let result = wait_for_result(test.handle, 41);
            assert_eq!(result["ok"], true);
            let key_id = result["key_id"].as_str().expect("verified key id").to_owned();
            assert!(matches!(
                read_marker(&test.store),
                MarkerState::Recorded(record) if record.phase == SetupPhase::ResultKnown
            ));
            crate::recovery::fail_write_number(&test.store, 1);
            let submitted = CString::new(key_id).unwrap();
            let refusal = take(unsafe {
                crate::mx_rust_ack_recovery_key(test.handle, submitted.as_ptr(), 42)
            });
            assert!(refusal.is_empty(), "the acknowledgement must be dispatched");
            let ack = wait_for_result(test.handle, 42);
            assert_eq!(ack["ok"], false);
            assert_eq!(ack["category"], "local_storage");
            assert_eq!(acknowledged_key(&test.store), None);
            assert!(matches!(
                read_marker(&test.store),
                MarkerState::Recorded(record) if record.phase == SetupPhase::ResultKnown
            ));
        }

        fn reset_key_bridge(
            store_name: &str,
            retire_on_upload: bool,
        ) -> (TestBridge, MatrixMockServer, Arc<Mutex<BTreeMap<String, Value>>>) {
            use std::sync::atomic::{AtomicBool, Ordering};

            let user = user_id!("@alice:example.org");
            let previous = SecretStorageKey::new();
            let mut initial_data = BTreeMap::new();
            initial_data.insert(DEFAULT_KEY.to_owned(), json!({"key": previous.key_id()}));
            initial_data
                .insert(key_event(previous.key_id()), json!(previous.event_content()));
            let data: Arc<Mutex<BTreeMap<String, Value>>> = Arc::new(Mutex::new(initial_data));
            let store = test_store(store_name);
            let store_arg = CString::new(store.to_string_lossy().as_bytes()).unwrap();
            let handle = crate::mx_rust_create(store_arg.as_ptr());
            assert!(!handle.is_null());
            let test = TestBridge { handle, store };
            let bridge = unsafe { crate::bridge(handle) }.expect("bridge");
            let timelines = Arc::clone(&bridge.timelines);
            let retired = Arc::new(AtomicBool::new(false));
            let server = bridge.runtime.block_on(MatrixMockServer::new());
            let client = bridge.runtime.block_on(async {
                server.mock_crypto_endpoints_preset().await;
                server
                    .mock_room_keys_version()
                    .expect_any_access_token()
                    .none()
                    .mount()
                    .await;
                server.mock_add_room_keys_version().ok().mount().await;
                let retired = Arc::clone(&retired);
                server
                    .mock_global_account_data(user, Arc::clone(&data), move |event_type, _| {
                        if retire_on_upload
                            && event_type.starts_with("m.secret_storage.")
                            && !retired.swap(true, Ordering::SeqCst)
                        {
                            timelines.advance_lifecycle();
                        }
                    })
                    .await;
                let client = server
                    .client_builder_for_crypto_end_to_end(user, device_id!("OWNER"))
                    .on_builder(|builder| {
                        builder.with_encryption_settings(crate::encryption_settings())
                    })
                    .build()
                    .await;
                client.encryption().wait_for_e2ee_initialization_tasks().await;
                server.mock_sync().ok_and_run(&client, |_| {}).await;
                client
                    .encryption()
                    .bootstrap_cross_signing(None)
                    .await
                    .expect("cross-signing identity");
                client
            });
            *bridge.client.lock().unwrap() = Some(client);
            (test, server, data)
        }

        #[test]
        fn recovery_interruption_reset_key_failures_keep_the_started_marker() {
            {
                let (test, _server, data) = reset_key_bridge("reset-key-result-failure", false);
                let before = data.lock().unwrap()[DEFAULT_KEY]["key"]
                    .as_str()
                    .unwrap()
                    .to_owned();
                crate::recovery::fail_result_known_write(&test.store);
                let action = CString::new("reset_key").unwrap();
                let started = take(unsafe {
                    crate::mx_rust_backup_action(test.handle, action.as_ptr(), 41)
                });
                assert!(started.is_empty(), "the reset must start");
                let result = wait_for_result(test.handle, 41);
                assert_eq!(result["action"], "reset_key");
                assert_eq!(result["ok"], true);
                assert!(
                    result["key_id"].is_null(),
                    "a key whose result could not be recorded is not offered for saving"
                );
                assert!(!result["recovery_key"].as_str().unwrap_or_default().is_empty());
                assert!(
                    result["category"].is_null(),
                    "the delivered result carries no failure category: {result}"
                );
                let after = data.lock().unwrap()[DEFAULT_KEY]["key"]
                    .as_str()
                    .unwrap()
                    .to_owned();
                assert_ne!(after, before, "the SDK did rotate the default key");
                let MarkerState::Recorded(record) = read_marker(&test.store) else {
                    panic!("the started marker must survive a failed result write");
                };
                assert_eq!(record.action, SetupAction::ResetKey);
                assert_eq!(record.phase, SetupPhase::MutationStarted);
                assert_eq!(record.post_key_id, None);
                assert_eq!(acknowledged_key(&test.store), None);
            }
            {
                let (test, server, _data) = reset_key_bridge("reset-key-retired-upload", true);
                let action = CString::new("reset_key").unwrap();
                let started = take(unsafe {
                    crate::mx_rust_backup_action(test.handle, action.as_ptr(), 41)
                });
                assert!(started.is_empty(), "the reset must start");
                let bridge = unsafe { crate::bridge(test.handle) }.expect("bridge");
                wait_for_secret_storage_upload(&bridge.runtime, &server);
                assert_no_result_for(test.handle, 41, Duration::from_secs(2));
                let MarkerState::Recorded(record) = read_marker(&test.store) else {
                    panic!("the interrupted attempt must keep its marker");
                };
                assert_eq!(record.action, SetupAction::ResetKey);
                assert_eq!(record.phase, SetupPhase::MutationStarted);
                assert_eq!(record.post_key_id, None);
                assert_eq!(acknowledged_key(&test.store), None);
                let requests = bridge
                    .runtime
                    .block_on(server.received_requests())
                    .unwrap_or_default();
                assert!(
                    requests.iter().any(|request| {
                        request.method.as_str() == "PUT"
                            && request.url.path().contains("/account_data/m.secret_storage.")
                    }),
                    "the secret-storage upload must have started"
                );
            }
        }

        #[test]
        fn recovery_interruption_restore_imports_before_backup_recovery_fails() {
            let user = user_id!("@alice:example.org");
            let data: Arc<Mutex<BTreeMap<String, Value>>> =
                Arc::new(Mutex::new(BTreeMap::new()));
            let store = test_store("restore-import-backup-failure");
            let store_arg = CString::new(store.to_string_lossy().as_bytes()).unwrap();
            let handle = crate::mx_rust_create(store_arg.as_ptr());
            assert!(!handle.is_null());
            let test = TestBridge { handle, store };
            let bridge = unsafe { crate::bridge(handle) }.expect("bridge");
            let server = bridge.runtime.block_on(MatrixMockServer::new());
            let version_none = bridge.runtime.block_on(async {
                server.mock_crypto_endpoints_preset().await;
                let guard = server
                    .mock_room_keys_version()
                    .expect_any_access_token()
                    .none()
                    .mount_as_scoped()
                    .await;
                server.mock_add_room_keys_version().ok().mount().await;
                server.mock_global_account_data(user, Arc::clone(&data), |_, _| {}).await;
                let client = server
                    .client_builder_for_crypto_end_to_end(user, device_id!("OWNER"))
                    .on_builder(|builder| builder.with_encryption_settings(crate::encryption_settings()))
                    .build()
                    .await;
                client.encryption().wait_for_e2ee_initialization_tasks().await;
                server.mock_sync().ok_and_run(&client, |_| {}).await;
                client
                    .encryption()
                    .bootstrap_cross_signing(None)
                    .await
                    .expect("cross-signing identity");
                *bridge.client.lock().unwrap() = Some(client);
                guard
            });
            let action = CString::new("enable").unwrap();
            let started =
                take(unsafe { crate::mx_rust_backup_action(test.handle, action.as_ptr(), 41) });
            assert!(started.is_empty());
            let enabled = wait_for_result(test.handle, 41);
            assert_eq!(enabled["ok"], true);
            let recovery_key =
                enabled["recovery_key"].as_str().expect("recovery key").to_owned();
            assert!(!recovery_key.is_empty());

            let requests = bridge
                .runtime
                .block_on(server.received_requests())
                .unwrap_or_default();
            let backup_created = requests
                .iter()
                .position(|request| {
                    request.method.as_str() == "POST"
                        && request.url.path().ends_with("/room_keys/version")
                })
                .expect("the backup version must be created");
            let secret_uploaded = requests
                .iter()
                .position(|request| {
                    request.method.as_str() == "PUT"
                        && request.url.path().contains("/account_data/m.secret_storage.")
                })
                .expect("the secret storage must be uploaded");
            assert!(
                backup_created < secret_uploaded,
                "backup creation precedes the secret-storage upload"
            );

            drop(version_none);
            bridge.runtime.block_on(async {
                server
                    .mock_room_keys_version()
                    .expect_any_access_token()
                    .error500()
                    .mount()
                    .await;
            });
            let key = CString::new(recovery_key).unwrap();
            let dispatched = take(unsafe {
                crate::mx_rust_recover_from_backup(test.handle, key.as_ptr())
            });
            assert!(dispatched.is_empty(), "the restore must be dispatched");
            let statuses = wait_for_recover_status(test.handle);
            assert_eq!(statuses[0]["state"], "attempted");
            let failed = statuses
                .iter()
                .find(|event| event["state"] == "failed")
                .expect("the restore must fail");
            assert_eq!(failed["category"], "server_refused");
            assert_eq!(
                failed["session_verified"].as_bool(),
                Some(true),
                "the secret import verified this session before the backup step failed"
            );
            assert_eq!(
                failed["backup_usable"].as_bool(),
                Some(true),
                "the imported session still holds the backup key; only the server read failed"
            );
            let MarkerState::Recorded(record) = read_marker(&test.store) else {
                panic!("the restore attempt must survive its backup failure");
            };
            assert_eq!(record.action, SetupAction::Recover);
            assert_eq!(record.phase, SetupPhase::MutationStarted);
            assert_eq!(acknowledged_key(&test.store), None);
            assert!(interrupted_setup_to_report(
                &test.store,
                next_bridge_id(),
                1
            ));
        }

        #[test]
        fn recovery_interruption_retired_during_secret_storage_upload_keeps_the_started_marker() {
            use std::sync::atomic::{AtomicBool, Ordering};

            let user = user_id!("@alice:example.org");
            let data: Arc<Mutex<BTreeMap<String, Value>>> =
                Arc::new(Mutex::new(BTreeMap::new()));
            let store = test_store("retired-during-ssss");
            let store_arg = CString::new(store.to_string_lossy().as_bytes()).unwrap();
            let handle = crate::mx_rust_create(store_arg.as_ptr());
            assert!(!handle.is_null());
            let test = TestBridge { handle, store };
            let bridge = unsafe { crate::bridge(handle) }.expect("bridge");
            let timelines = Arc::clone(&bridge.timelines);
            let retired = Arc::new(AtomicBool::new(false));
            let server = bridge.runtime.block_on(MatrixMockServer::new());
            let client = bridge.runtime.block_on(async {
                server.mock_crypto_endpoints_preset().await;
                server.mock_room_keys_version().expect_any_access_token().none().mount().await;
                server.mock_add_room_keys_version().ok().mount().await;
                let retired = Arc::clone(&retired);
                let timelines = Arc::clone(&timelines);
                server
                    .mock_global_account_data(user, Arc::clone(&data), move |event_type, _| {
                        if event_type.starts_with("m.secret_storage.")
                            && !retired.swap(true, Ordering::SeqCst)
                        {
                            timelines.advance_lifecycle();
                        }
                    })
                    .await;
                let client = server
                    .client_builder_for_crypto_end_to_end(user, device_id!("OWNER"))
                    .on_builder(|builder| builder.with_encryption_settings(crate::encryption_settings()))
                    .build()
                    .await;
                client.encryption().wait_for_e2ee_initialization_tasks().await;
                server.mock_sync().ok_and_run(&client, |_| {}).await;
                client
            });
            *bridge.client.lock().unwrap() = Some(client);

            let action = CString::new("enable").unwrap();
            let started =
                take(unsafe { crate::mx_rust_backup_action(test.handle, action.as_ptr(), 41) });
            assert!(started.is_empty());
            wait_for_secret_storage_upload(&bridge.runtime, &server);
            assert_no_result_for(test.handle, 41, Duration::from_secs(2));
            let MarkerState::Recorded(record) = read_marker(&test.store) else {
                panic!("the interrupted attempt must keep its marker");
            };
            assert_eq!(record.phase, SetupPhase::MutationStarted);
            let requests = bridge
                .runtime
                .block_on(server.received_requests())
                .unwrap_or_default();
            assert!(
                requests.iter().any(|request| {
                    request.method.as_str() == "POST"
                        && request.url.path().ends_with("/room_keys/version")
                }),
                "the backup version must be created before the interruption"
            );
            assert!(
                requests.iter().any(|request| {
                    request.method.as_str() == "PUT"
                        && request.url.path().contains("/account_data/m.secret_storage.")
                }),
                "the secret-storage upload must have started"
            );
        }
    }

    #[tokio::test]
    async fn retirement_while_facts_are_pending_writes_no_marker() {
        let store = test_store("retire-facts");
        let events: crate::EventQueueRef =
            std::sync::Arc::new(std::sync::Mutex::new(std::collections::VecDeque::new()));
        let timelines = crate::timeline::TimelineRegistry::new(events);
        let lifecycle = timelines.lifecycle();
        let facts = async {
            timelines.advance_lifecycle();
            RecoveryFacts::unknown()
        };
        let start = crate::prepare_recovery_marker(
            &store,
            SetupAction::Enable,
            lifecycle,
            &timelines,
            facts,
        )
        .await;
        assert!(matches!(start, crate::MarkerStart::Stale));
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }



    fn key_id(value: &str) -> SsssKeyId {
        SsssKeyId::public(value).expect("public key id")
    }

    fn facts(
        ssss_key_id: Option<&str>,
        backup_exists: bool,
        backup_enabled_here: bool,
        own_cross_signed: bool,
    ) -> RecoveryFacts {
        RecoveryFacts::new(
            ssss_key_id.map(key_id),
            Some(backup_exists),
            Some(backup_enabled_here),
            Some(own_cross_signed),
        )
    }

    fn snapshot(identity: FactsIdentity, facts: RecoveryFacts) -> FreshFacts {
        FreshFacts { identity, facts, failure: None }
    }

    fn setup_record(
        action: SetupAction,
        phase: SetupPhase,
        pre: RecoveryFacts,
        post_key_id: Option<&str>,
    ) -> SetupRecord {
        SetupRecord {
            v: MARKER_VERSION,
            action,
            phase,
            attempt: 7,
            pre,
            post_key_id: post_key_id.map(key_id),
            started_ms: 0,
        }
    }

    fn verdict(
        marker: &MarkerState,
        fresh: &FreshFacts,
        acknowledged: Option<&SsssKeyId>,
        current: FactsIdentity,
        operation_in_flight: bool,
    ) -> RecoveryReconciliation {
        reconcile(ReconcileInputs {
            marker,
            fresh,
            acknowledged,
            current,
            operation_in_flight,
        })
    }

    struct MockSource {
        backup_exists: Result<bool, ()>,
        backup_enabled: bool,
        cross_signed: Result<bool, ()>,
        key_id: Result<Option<&'static str>, ()>,
    }

    impl RecoveryFactsSource for MockSource {
        fn backup_exists_on_server(
            &self,
        ) -> impl std::future::Future<Output = Result<bool, ()>> + Send {
            let value = self.backup_exists;
            async move { value }
        }

        fn backup_enabled_here(&self) -> impl std::future::Future<Output = bool> + Send {
            let value = self.backup_enabled;
            async move { value }
        }

        fn own_cross_signed(
            &self,
        ) -> impl std::future::Future<Output = Result<bool, ()>> + Send {
            let value = self.cross_signed;
            async move { value }
        }

        fn ssss_key_id(
            &self,
        ) -> impl std::future::Future<Output = Result<Option<SsssKeyId>, ()>> + Send {
            let value = self.key_id.map(|id| id.map(key_id));
            async move { value }
        }
    }

    #[tokio::test]
    async fn a_fact_read_that_misses_the_deadline_is_unknown_and_keeps_the_marker() {
        struct Hanging;
        impl RecoveryFactsSource for Hanging {
            fn backup_exists_on_server(
                &self,
            ) -> impl std::future::Future<Output = Result<bool, ()>> + Send {
                async { std::future::pending::<Result<bool, ()>>().await }
            }

            fn backup_enabled_here(&self) -> impl std::future::Future<Output = bool> + Send {
                async { std::future::pending::<bool>().await }
            }

            fn own_cross_signed(
                &self,
            ) -> impl std::future::Future<Output = Result<bool, ()>> + Send {
                async { std::future::pending::<Result<bool, ()>>().await }
            }

            fn ssss_key_id(
                &self,
            ) -> impl std::future::Future<Output = Result<Option<SsssKeyId>, ()>> + Send {
                async { std::future::pending::<Result<Option<SsssKeyId>, ()>>().await }
            }
        }

        let identity = FactsIdentity { lifecycle: 4, attempt: 7 };
        let found =
            collect_fresh_facts_until(&Hanging, identity, std::future::ready(())).await;
        assert_eq!(found.failure, Some(FactsFailure::Timeout));
        assert_eq!(found.facts, RecoveryFacts::unknown());
        assert!(!found.complete());

        let marker = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::Prepared,
            RecoveryFacts::unknown(),
            None,
        ));
        let state = verdict(&marker, &found, None, identity, false);
        assert_eq!(state, RecoveryReconciliation::Unknown);
        assert!(!state.clears_marker());
    }

    #[tokio::test]
    async fn a_failed_read_is_not_a_false_fact() {
        let identity = FactsIdentity { lifecycle: 4, attempt: 7 };
        let source = MockSource {
            backup_exists: Err(()),
            backup_enabled: true,
            cross_signed: Ok(true),
            key_id: Ok(Some("key-a")),
        };
        let found =
            collect_fresh_facts(&source, identity, Duration::from_secs(10)).await;
        assert_eq!(found.failure, Some(FactsFailure::Read));
        assert_eq!(
            found.facts.backup_exists, None,
            "a failed read must not become false"
        );
        assert!(!found.complete());

        let marker = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::Prepared,
            RecoveryFacts::unknown(),
            None,
        ));
        assert_eq!(
            verdict(&marker, &found, None, identity, false),
            RecoveryReconciliation::Unknown
        );
    }

    #[test]
    fn a_missing_key_and_an_unread_key_are_different_facts() {
        let identity = FactsIdentity { lifecycle: 4, attempt: 7 };
        let missing_key = snapshot(identity, facts(None, true, true, true));
        assert!(missing_key.complete());

        let prepared = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::Prepared,
            RecoveryFacts::unknown(),
            None,
        ));
        assert_eq!(
            verdict(&prepared, &missing_key, None, identity, false),
            RecoveryReconciliation::NoChange
        );

        let unread = FreshFacts {
            identity,
            facts: facts(Some("key-a"), true, true, true),
            failure: Some(FactsFailure::Read),
        };
        assert!(!unread.complete());
        assert_eq!(
            verdict(&prepared, &unread, None, identity, false),
            RecoveryReconciliation::Unknown
        );
    }

    #[test]
    fn the_reconciliation_state_table_covers_each_evidence_row() {
        use RecoveryReconciliation::*;
        let identity = FactsIdentity { lifecycle: 4, attempt: 7 };
        let healthy = facts(Some("key-a"), true, true, true);
        let good = snapshot(identity, healthy.clone());
        let ack = key_id("key-a");

        assert_eq!(
            verdict(&MarkerState::Unknown, &good, Some(&ack), identity, false),
            Unknown,
            "a corrupt marker stays unknown"
        );

        let prepared = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::Prepared,
            RecoveryFacts::unknown(),
            None,
        ));
        let failed = FreshFacts {
            identity,
            facts: RecoveryFacts::unknown(),
            failure: Some(FactsFailure::Read),
        };
        assert_eq!(
            verdict(&prepared, &failed, Some(&ack), identity, false),
            Unknown,
            "a failed fact fetch stays unknown"
        );
        assert_eq!(
            verdict(
                &prepared,
                &good,
                Some(&ack),
                FactsIdentity { lifecycle: 4, attempt: 8 },
                false,
            ),
            Unknown,
            "a conflicting attempt stays unknown"
        );
        assert_eq!(
            verdict(
                &prepared,
                &good,
                Some(&ack),
                FactsIdentity { lifecycle: 5, attempt: 7 },
                false,
            ),
            Unknown,
            "a stale account lifecycle stays unknown"
        );

        assert_eq!(
            verdict(&prepared, &good, None, identity, false),
            NoChange,
            "prepared proves the mutation never started"
        );

        let started = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::MutationStarted,
            healthy.clone(),
            None,
        ));
        assert_eq!(
            verdict(&started, &good, Some(&ack), identity, false),
            ReconcileRequired,
            "equal IDs after mutation_started are not proof of no change"
        );

        let rotated = snapshot(identity, facts(Some("key-b"), true, true, true));
        assert_eq!(
            verdict(&started, &rotated, Some(&ack), identity, false),
            KeyNotAcknowledged,
            "a new current key must stay unacknowledged"
        );

        let done = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::ResultKnown,
            healthy.clone(),
            Some("key-a"),
        ));
        assert_eq!(
            verdict(&done, &good, Some(&ack), identity, false),
            Reconciled,
            "known postcondition, healthy facts, matching acknowledgement"
        );
        assert_eq!(
            verdict(&done, &good, None, identity, false),
            KeyNotAcknowledged,
            "a successful setup alone does not prove the user saved the key"
        );

        let partial_mint = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::ResultKnown,
            healthy.clone(),
            Some("key-a"),
        ));
        let not_backed_up = snapshot(identity, facts(Some("key-a"), true, false, true));
        assert_eq!(
            verdict(&partial_mint, &not_backed_up, Some(&ack), identity, false),
            RecoveryPartlyApplied,
            "a mint without a usable backup is not green health"
        );

        let restore = MarkerState::Recorded(setup_record(
            SetupAction::Recover,
            SetupPhase::MutationStarted,
            RecoveryFacts::unknown(),
            None,
        ));
        let partly = snapshot(identity, facts(Some("key-a"), false, true, true));
        assert_eq!(
            verdict(&restore, &partly, Some(&ack), identity, false),
            RecoveryPartlyApplied,
            "an interrupted restore reports what actually applied"
        );

        let same_restore = MarkerState::Recorded(setup_record(
            SetupAction::Recover,
            SetupPhase::MutationStarted,
            healthy.clone(),
            None,
        ));
        assert_eq!(
            verdict(&same_restore, &good, Some(&ack), identity, false),
            ReconcileRequired,
            "restore facts that match the baseline cannot prove it applied anything"
        );

        let restore_done = MarkerState::Recorded(setup_record(
            SetupAction::Recover,
            SetupPhase::ResultKnown,
            healthy.clone(),
            None,
        ));
        assert_eq!(
            verdict(&restore_done, &good, Some(&ack), identity, false),
            Reconciled,
            "only a recorded restore result may reconcile"
        );
        let restore_with_key = MarkerState::Recorded(setup_record(
            SetupAction::Recover,
            SetupPhase::ResultKnown,
            healthy.clone(),
            Some("key-a"),
        ));
        assert_eq!(
            verdict(&restore_with_key, &good, Some(&ack), identity, false),
            Unknown,
            "a restore must not record a minted key"
        );

        let stale_mint = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::ResultKnown,
            healthy.clone(),
            Some("key-b"),
        ));
        assert_eq!(
            verdict(&stale_mint, &good, Some(&ack), identity, false),
            Unknown,
            "a recorded result that is not the current key cannot be reconciled"
        );
        let no_result_key = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::ResultKnown,
            healthy.clone(),
            None,
        ));
        assert_eq!(
            verdict(&no_result_key, &good, Some(&ack), identity, false),
            ReconcileRequired,
            "a minted key without a recorded identity is unproven"
        );
        let unknown_action = MarkerState::Recorded(setup_record(
            SetupAction::Unknown,
            SetupPhase::ResultKnown,
            healthy.clone(),
            Some("key-a"),
        ));
        assert_eq!(
            verdict(&unknown_action, &good, Some(&ack), identity, false),
            ReconcileRequired,
            "without the action the recorded result cannot be interpreted"
        );
    }

    #[test]
    fn matching_ids_after_a_started_mutation_are_not_no_change() {
        let identity = FactsIdentity { lifecycle: 2, attempt: 9 };
        let ack = key_id("key-a");
        let before = facts(Some("key-a"), true, true, true);
        let marker = MarkerState::Recorded(setup_record(
            SetupAction::ResetKey,
            SetupPhase::MutationStarted,
            before.clone(),
            None,
        ));
        let found = snapshot(identity, before);
        let state = verdict(&marker, &found, Some(&ack), identity, false);
        assert_ne!(state, RecoveryReconciliation::NoChange);
        assert_ne!(state, RecoveryReconciliation::Reconciled);
        assert_eq!(state, RecoveryReconciliation::ReconcileRequired);
        assert!(!state.clears_marker());
    }

    #[test]
    fn a_changed_key_identity_needs_acknowledgement_before_health_is_green() {
        use RecoveryReconciliation::*;
        let identity = FactsIdentity { lifecycle: 2, attempt: 9 };
        let before = facts(Some("key-a"), true, true, true);
        let after = snapshot(identity, facts(Some("key-b"), true, true, true));
        let marker = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::MutationStarted,
            before.clone(),
            None,
        ));

        let old_ack = key_id("key-a");
        let state = verdict(&marker, &after, Some(&old_ack), identity, false);
        assert_eq!(state, KeyNotAcknowledged);
        assert!(!state.clears_marker());
        assert_eq!(
            verdict(&marker, &after, None, identity, false),
            KeyNotAcknowledged,
            "an unacknowledged current key is the same notice"
        );

        let new_ack = key_id("key-b");
        let done = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::ResultKnown,
            before,
            Some("key-b"),
        ));
        assert_eq!(
            verdict(&done, &after, Some(&new_ack), identity, false),
            Reconciled
        );
    }

    #[test]
    fn a_stale_account_result_never_reaches_green_health() {
        let identity = FactsIdentity { lifecycle: 2, attempt: 9 };
        let found = snapshot(identity, facts(Some("key-a"), true, true, true));
        let ack = key_id("key-a");
        let done = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::ResultKnown,
            RecoveryFacts::unknown(),
            Some("key-a"),
        ));
        assert_eq!(
            verdict(
                &done,
                &found,
                Some(&ack),
                FactsIdentity { lifecycle: 3, attempt: 9 },
                false,
            ),
            RecoveryReconciliation::Unknown
        );
        assert_eq!(
            verdict(
                &done,
                &found,
                Some(&ack),
                FactsIdentity { lifecycle: 2, attempt: 10 },
                false,
            ),
            RecoveryReconciliation::Unknown
        );
    }

    #[test]
    fn a_running_setup_is_never_reconciled() {
        let identity = FactsIdentity { lifecycle: 2, attempt: 9 };
        let found = snapshot(identity, facts(Some("key-a"), true, true, true));
        let ack = key_id("key-a");
        let done = MarkerState::Recorded(setup_record(
            SetupAction::Enable,
            SetupPhase::ResultKnown,
            RecoveryFacts::unknown(),
            Some("key-a"),
        ));
        assert_eq!(
            verdict(&done, &found, Some(&ack), identity, true),
            RecoveryReconciliation::Unknown
        );
    }

    #[test]
    fn a_finished_marker_with_a_matching_acknowledgement_is_reconciled() {
        use RecoveryReconciliation::*;
        let identity = FactsIdentity { lifecycle: 2, attempt: 0 };
        let found = snapshot(identity, facts(Some("key-a"), true, true, true));
        let ack = key_id("key-a");
        assert_eq!(verdict(&MarkerState::Absent, &found, Some(&ack), identity, false), Reconciled);
        assert_eq!(
            verdict(&MarkerState::Absent, &found, None, identity, false),
            KeyNotAcknowledged
        );
    }

    #[test]
    fn only_no_change_or_reconciled_can_remove_the_marker() {
        use RecoveryReconciliation::*;
        for state in [Unknown, ReconcileRequired, KeyNotAcknowledged, RecoveryPartlyApplied] {
            assert!(!state.clears_marker(), "{state:?}");
        }
        assert!(NoChange.clears_marker());
        assert!(Reconciled.clears_marker());

        let store = test_store("settle");
        let marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let identity = FactsIdentity { lifecycle: 5, attempt: marker.attempt() };
        drop(marker);
        for state in [Unknown, ReconcileRequired, KeyNotAcknowledged, RecoveryPartlyApplied] {
            assert!(
                !settle_marker(&store, identity, 5, state),
                "{state:?} must keep the marker"
            );
            assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        }
        assert!(
            !settle_marker(
                &store,
                FactsIdentity { lifecycle: 5, attempt: identity.attempt + 1 },
                5,
                NoChange,
            ),
            "a newer attempt is not this one"
        );
        assert!(
            !settle_marker(&store, identity, 6, NoChange),
            "a retired lifecycle cannot settle"
        );
        assert!(settle_marker(&store, identity, 5, NoChange));
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_stale_settlement_cannot_remove_a_newer_attempt() {
        use RecoveryReconciliation::NoChange;
        let store = test_store("stale-settle");
        let first =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let first_identity = FactsIdentity { lifecycle: 3, attempt: first.attempt() };
        drop(first);

        let second =
            SetupMarker::begin(&store, SetupAction::ResetKey, RecoveryFacts::unknown()).unwrap();
        let second_attempt = second.attempt();
        drop(second);

        assert!(
            !settle_marker(&store, first_identity, 3, NoChange),
            "the first attempt's verdict must not delete the second marker"
        );
        match read_marker(&store) {
            MarkerState::Recorded(record) => assert_eq!(record.attempt, second_attempt),
            other => panic!("expected the newer marker, got {other:?}"),
        }
        let second_identity =
            FactsIdentity { lifecycle: 3, attempt: second_attempt };
        assert!(settle_marker(&store, second_identity, 3, NoChange));
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_settlement_revalidates_the_running_attempt_and_lifecycle() {
        use RecoveryReconciliation::NoChange;
        let store = test_store("settle-guard");
        let running =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let identity = FactsIdentity { lifecycle: 4, attempt: running.attempt() };
        assert!(
            !settle_marker(&store, identity, 4, NoChange),
            "a running setup cannot settle"
        );
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        drop(running);
        assert!(
            !settle_marker(&store, identity, 5, NoChange),
            "a retired lifecycle cannot settle"
        );
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        assert!(settle_marker(&store, identity, 4, NoChange));
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_stored_reconciliation_rejects_a_newer_attempt() {
        let store = test_store("stored");
        let marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let attempt = marker.attempt();
        assert_eq!(marker_identity(&store, 6), FactsIdentity { lifecycle: 6, attempt });
        drop(marker);

        let found = snapshot(
            marker_identity(&store, 6),
            facts(Some("key-a"), true, true, true),
        );
        let ack = key_id("key-a");
        assert_eq!(
            reconcile_stored(&store, &found, Some(&ack), 6),
            RecoveryReconciliation::NoChange
        );

        let newer =
            SetupMarker::begin(&store, SetupAction::ResetKey, RecoveryFacts::unknown()).unwrap();
        assert_ne!(newer.attempt(), attempt);
        drop(newer);
        assert_eq!(
            reconcile_stored(&store, &found, Some(&ack), 6),
            RecoveryReconciliation::Unknown,
            "a snapshot from the older attempt is stale"
        );
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_setup_in_progress_is_never_reconciled() {
        let store = test_store("in-flight");
        let marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        assert!(setup_in_flight(&store));
        let found = snapshot(
            marker_identity(&store, 1),
            facts(Some("key-a"), true, true, true),
        );
        let ack = key_id("key-a");
        assert_eq!(
            reconcile_stored(&store, &found, Some(&ack), 1),
            RecoveryReconciliation::Unknown
        );
        drop(marker);
        assert!(!setup_in_flight(&store));
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);
    }

    fn marker_for_key(store: &Path, key: &SsssKeyId) -> SetupMarker {
        let mut marker =
            SetupMarker::begin(store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        marker.mutation_started().unwrap();
        marker.result_known(Some(key.clone())).unwrap();
        marker
    }

    #[test]
    fn an_acknowledgement_for_key_a_cannot_mark_a_rotated_key_b_saved() {
        let store = test_store("ack-rotation");
        let a = SsssKeyId::public("public-key-a").unwrap();
        let b = SsssKeyId::public("public-key-b").unwrap();
        let first = marker_for_key(&store, &a);
        let first_attempt = Some(first.attempt());
        drop(first);

        assert_eq!(
            record_key_acknowledgement(&store, &a, Some(&a), first_attempt),
            AckOutcome::Recorded
        );
        assert_eq!(acknowledged_key(&store), Some(a.clone()));
        assert!(matches!(read_marker(&store), MarkerState::Absent));

        let second = marker_for_key(&store, &b);
        let second_attempt = Some(second.attempt());
        drop(second);
        assert_eq!(
            record_key_acknowledgement(&store, &a, Some(&b), second_attempt),
            AckOutcome::KeyChanged
        );
        assert_eq!(
            record_key_acknowledgement(&store, &a, Some(&b), first_attempt),
            AckOutcome::KeyChanged
        );
        assert_eq!(acknowledged_key(&store), Some(a), "B must not look saved");
        assert!(
            matches!(read_marker(&store), MarkerState::Recorded(_)),
            "the rotated marker stays for reconciliation"
        );

        assert_eq!(
            record_key_acknowledgement(&store, &b, Some(&b), second_attempt),
            AckOutcome::Recorded
        );
        assert_eq!(acknowledged_key(&store), Some(b));
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn unavailable_key_facts_never_mark_a_key_saved() {
        let store = test_store("ack-unknown");
        let a = SsssKeyId::public("public-key-a").unwrap();
        let marker = marker_for_key(&store, &a);
        let attempt = Some(marker.attempt());
        drop(marker);

        assert_eq!(
            record_key_acknowledgement(&store, &a, None, attempt),
            AckOutcome::FactsUnavailable
        );
        assert_eq!(acknowledged_key(&store), None);
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn acknowledging_a_key_preserves_markers_without_a_matching_known_result() {
        let store = test_store("ack-unresolved-marker");
        let a = SsssKeyId::public("public-key-a").unwrap();
        let b = SsssKeyId::public("public-key-b").unwrap();
        for (phase, post) in [
            (SetupPhase::Prepared, None),
            (SetupPhase::MutationStarted, None),
            (SetupPhase::ResultKnown, None),
            (SetupPhase::ResultKnown, Some(b)),
        ] {
            let mut marker = SetupMarker::begin(
                &store, SetupAction::ResetKey, RecoveryFacts::unknown(),
            ).unwrap();
            if phase != SetupPhase::Prepared {
                marker.mutation_started().unwrap();
            }
            if phase == SetupPhase::ResultKnown {
                marker.result_known(post).unwrap();
            }
            let attempt = Some(marker.attempt());
            let before = marker_bytes(&store);
            drop(marker);
            assert_eq!(
                record_key_acknowledgement(&store, &a, Some(&a), attempt),
                AckOutcome::ReconciliationPending
            );
            assert!(AckOutcome::ReconciliationPending.recorded());
            assert_eq!(
                AckOutcome::ReconciliationPending.category(),
                "reconcile_required"
            );
            assert_eq!(acknowledged_key(&store), Some(a.clone()));
            assert_eq!(marker_bytes(&store), before, "phase: {phase:?}");
        }
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_new_setup_attempt_between_confirmation_and_apply_is_refused() {
        let store = test_store("ack-race");
        let a = SsssKeyId::public("public-key-a").unwrap();
        let b = SsssKeyId::public("public-key-b").unwrap();
        let first = marker_for_key(&store, &a);
        let first_attempt = Some(first.attempt());
        drop(first);
        let second = marker_for_key(&store, &b);
        let second_attempt = second.attempt();
        drop(second);

        assert_eq!(
            record_key_acknowledgement(&store, &b, Some(&b), first_attempt),
            AckOutcome::StaleAttempt
        );
        assert_eq!(
            record_key_acknowledgement(&store, &b, Some(&b), None),
            AckOutcome::StaleAttempt,
            "a marker that appeared after dispatch is a newer attempt"
        );
        assert_eq!(acknowledged_key(&store), None);
        match read_marker(&store) {
            MarkerState::Recorded(record) => assert_eq!(record.attempt, second_attempt),
            other => panic!("expected the newer marker, got {other:?}"),
        }
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_failed_acknowledgement_write_leaves_the_previous_saved_key_and_marker() {
        let store = test_store("ack-write-failure");
        let a = SsssKeyId::public("public-key-a").unwrap();
        let b = SsssKeyId::public("public-key-b").unwrap();
        let first = marker_for_key(&store, &a);
        let first_attempt = Some(first.attempt());
        drop(first);
        assert_eq!(
            record_key_acknowledgement(&store, &a, Some(&a), first_attempt),
            AckOutcome::Recorded
        );
        let before = std::fs::read(store.join(KEY_ACK_FILE)).unwrap();

        let second = marker_for_key(&store, &b);
        let second_attempt = Some(second.attempt());
        drop(second);
        fail_next_replace();
        assert_eq!(
            record_key_acknowledgement(&store, &b, Some(&b), second_attempt),
            AckOutcome::Storage
        );
        assert_eq!(
            std::fs::read(store.join(KEY_ACK_FILE)).unwrap(),
            before,
            "the previous record must survive a failed replacement"
        );
        assert_eq!(acknowledged_key(&store), Some(a), "B must not look saved");
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        let leftovers: Vec<String> = std::fs::read_dir(&store)
            .unwrap()
            .map(|entry| entry.unwrap().file_name().to_string_lossy().into_owned())
            .filter(|name| name != SETUP_MARKER && name != KEY_ACK_FILE)
            .collect();
        assert!(leftovers.is_empty(), "temporary files left behind: {leftovers:?}");
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn only_a_valid_versioned_ack_record_counts_as_saved() {
        let store = test_store("ack-schema");
        let a = SsssKeyId::public("public-key-a").unwrap();
        let path = store.join(KEY_ACK_FILE);
        let valid = KeyAcknowledgement { v: ACK_VERSION, key_id: a.clone() };
        let mut unknown_version = serde_json::to_value(&valid).unwrap();
        unknown_version["v"] = 2.into();
        let mut extra = serde_json::to_value(&valid).unwrap();
        extra.as_object_mut().unwrap().insert("extra".to_owned(), true.into());
        let mut bad_key = serde_json::to_value(&valid).unwrap();
        bad_key["key_id"] = "has space".into();
        let cases = [
            Vec::new(),
            b"{".to_vec(),
            serde_json::to_vec(&unknown_version).unwrap(),
            serde_json::to_vec(&extra).unwrap(),
            serde_json::to_vec(&bad_key).unwrap(),
        ];
        for body in cases {
            std::fs::write(&path, &body).unwrap();
            assert_eq!(
                acknowledged_key(&store),
                None,
                "{}",
                String::from_utf8_lossy(&body)
            );
        }
        std::fs::write(&path, serde_json::to_vec(&valid).unwrap()).unwrap();
        assert_eq!(acknowledged_key(&store), Some(a));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[cfg(unix)]
    #[test]
    fn the_saved_key_record_is_private_and_carries_no_secret_material() {
        use std::os::unix::fs::PermissionsExt;
        let store = test_store("ack-private");
        let secret = "EsT s3cr3t RECOVERY key SENTINEL aBcD";
        let a = SsssKeyId::public("public-key-a").unwrap();
        let marker = marker_for_key(&store, &a);
        let attempt = Some(marker.attempt());
        drop(marker);
        assert_eq!(
            record_key_acknowledgement(&store, &a, Some(&a), attempt),
            AckOutcome::Recorded
        );
        let path = store.join(KEY_ACK_FILE);
        let text = std::fs::read_to_string(&path).unwrap();
        assert!(!text.contains(secret));
        let value: serde_json::Value = serde_json::from_str(&text).unwrap();
        let mut keys: Vec<&str> =
            value.as_object().unwrap().keys().map(String::as_str).collect();
        keys.sort_unstable();
        assert_eq!(keys, ["key_id", "v"]);
        let mode = std::fs::metadata(&path).unwrap().permissions().mode();
        assert_eq!(mode & 0o077, 0, "group and others must not read the record");
        let _ = std::fs::remove_dir_all(&store);
    }

    #[tokio::test]
    async fn retirement_while_the_key_identity_is_pending_writes_no_saved_flag() {
        let store = test_store("ack-retired");
        let a = SsssKeyId::public("public-key-a").unwrap();
        let marker = marker_for_key(&store, &a);
        let attempt = Some(marker.attempt());
        drop(marker);
        let events: crate::EventQueueRef =
            std::sync::Arc::new(std::sync::Mutex::new(std::collections::VecDeque::new()));
        let timelines = crate::timeline::TimelineRegistry::new(events);
        let lifecycle = timelines.lifecycle();
        let pending = async {
            timelines.advance_lifecycle();
            Some(a.clone())
        };
        let outcome = crate::confirm_and_acknowledge_key(
            &store, &a, lifecycle, &timelines, attempt, pending,
        )
        .await;
        assert_eq!(outcome, None);
        assert_eq!(acknowledged_key(&store), None);
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[tokio::test]
    async fn confirmation_and_apply_agree_on_the_key_before_recording() {
        let store = test_store("ack-confirm-apply");
        let a = SsssKeyId::public("public-key-a").unwrap();
        let b = SsssKeyId::public("public-key-b").unwrap();
        let marker = marker_for_key(&store, &a);
        let attempt = Some(marker.attempt());
        drop(marker);
        let events: crate::EventQueueRef =
            std::sync::Arc::new(std::sync::Mutex::new(std::collections::VecDeque::new()));
        let timelines = crate::timeline::TimelineRegistry::new(events);
        let lifecycle = timelines.lifecycle();
        let changed = async { Some(b.clone()) };
        assert_eq!(
            crate::confirm_and_acknowledge_key(
                &store, &a, lifecycle, &timelines, attempt, changed,
            )
            .await,
            Some(AckOutcome::KeyChanged)
        );
        assert_eq!(acknowledged_key(&store), None);
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_retired_acknowledgement_operation_cannot_settle_as_saved() {
        use crate::opoutcome::{
            Admission, Family, Ledger, OperationKey, Settlement, Terminal,
        };
        let ledger = Ledger::new(4);
        let key = OperationKey::new(3, 9, 21);
        let Admission::Accepted(guard) = ledger.admit(key, Family::Identity) else {
            panic!("the acknowledgement operation must be admitted");
        };
        assert_eq!(ledger.retire_lifecycle(3, 9), 1);
        assert_eq!(guard.finish(Terminal::Succeeded), Settlement::Stale);
        assert!(
            ledger.take_terminal(&key).is_none(),
            "a retired account must not deliver a saved terminal"
        );
    }

    struct ControlledPreflight {
        started: tokio::sync::Mutex<Option<tokio::sync::oneshot::Sender<()>>>,
        release: std::sync::Arc<tokio::sync::Notify>,
    }

    impl RecoveryFactsSource for ControlledPreflight {
        fn backup_exists_on_server(
            &self,
        ) -> impl std::future::Future<Output = Result<bool, ()>> + Send {
            async move {
                let sender = self.started.lock().await.take();
                if let Some(sender) = sender {
                    let _ = sender.send(());
                }
                self.release.notified().await;
                Ok(true)
            }
        }

        fn backup_enabled_here(&self) -> impl std::future::Future<Output = bool> + Send {
            async { false }
        }

        fn own_cross_signed(
            &self,
        ) -> impl std::future::Future<Output = Result<bool, ()>> + Send {
            async { Ok(false) }
        }

        fn ssss_key_id(
            &self,
        ) -> impl std::future::Future<Output = Result<Option<SsssKeyId>, ()>> + Send {
            async { Ok(None) }
        }
    }

    #[tokio::test]
    async fn a_retired_preflight_cannot_replace_the_current_marker() {
        let store = test_store("recover-retired-preflight");
        let (started_tx, started_rx) = tokio::sync::oneshot::channel();
        let release = std::sync::Arc::new(tokio::sync::Notify::new());
        let source = ControlledPreflight {
            started: tokio::sync::Mutex::new(Some(started_tx)),
            release: std::sync::Arc::clone(&release),
        };
        let expected = read_marker(&store);
        let identity = FactsIdentity {
            lifecycle: 6,
            attempt: marker_attempt(&expected),
        };
        let mut facts = std::pin::pin!(collect_fresh_facts(
            &source,
            identity,
            Duration::from_secs(10),
        ));
        tokio::select! {
            _ = started_rx => {}
            _ = &mut facts => panic!("the fact read finished before it was released"),
        }

        let current = SetupMarker::begin(
            &store,
            SetupAction::Recover,
            RecoveryFacts::unknown(),
        )
        .unwrap();
        let current_attempt = current.attempt();
        let before = marker_bytes(&store);
        let live = std::sync::atomic::AtomicBool::new(false);
        release.notify_one();
        let fresh = facts.await;
        assert!(fresh.complete());

        let claim = SetupMarker::begin_claimed(
            &store,
            SetupAction::Recover,
            fresh.facts,
            &expected,
            || live.load(std::sync::atomic::Ordering::SeqCst),
        );
        assert!(
            matches!(claim, Err(ClaimError::Stale)),
            "a retired preflight must not claim the marker"
        );
        assert_eq!(
            marker_bytes(&store),
            before,
            "the current attempt's marker must survive unchanged"
        );
        assert_eq!(marker_attempt(&read_marker(&store)), current_attempt);
        assert_eq!(
            phase_on_disk(&store),
            Some(SetupPhase::Prepared),
            "the stale preflight must not record a started mutation"
        );
        drop(current);
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_busy_claim_reports_a_failure_and_leaves_the_newer_marker() {
        let store = test_store("recover-busy");
        let expected = MarkerState::Absent;
        let current = SetupMarker::begin(
            &store,
            SetupAction::Recover,
            RecoveryFacts::unknown(),
        )
        .unwrap();
        let current_attempt = current.attempt();
        let before = marker_bytes(&store);

        let rewritten = SetupMarker::begin_claimed(
            &store,
            SetupAction::Recover,
            RecoveryFacts::unknown(),
            &expected,
            || true,
        );
        assert!(
            matches!(rewritten, Err(ClaimError::Busy)),
            "a marker rewritten after the preflight snapshot is Busy, not Stale"
        );

        let expected_current = read_marker(&store);
        let in_flight = SetupMarker::begin_claimed(
            &store,
            SetupAction::Recover,
            RecoveryFacts::unknown(),
            &expected_current,
            || true,
        );
        assert!(
            matches!(in_flight, Err(ClaimError::Busy)),
            "a claim while another attempt is in flight is Busy"
        );

        assert_eq!(
            recover_claim_failure_category(&ClaimError::Busy, true),
            Some("local_storage_unavailable"),
            "a live lifecycle must settle the visible Recovery key operation"
        );
        assert_eq!(
            recover_claim_failure_category(&ClaimError::Busy, false),
            None,
            "a retired lifecycle stays silent"
        );
        assert_eq!(
            recover_claim_failure_category(&ClaimError::Stale, true),
            None
        );
        assert_eq!(marker_bytes(&store), before);
        assert_eq!(marker_attempt(&read_marker(&store)), current_attempt);
        assert_eq!(phase_on_disk(&store), Some(SetupPhase::Prepared));
        drop(current);
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_failure_before_import_does_not_keep_a_restore_marker() {
        for category in [
            "recovery_key_wrong",
            "recovery_key_malformed",
            "no_secret_storage",
            "secret_storage_unsupported",
        ] {
            assert!(recover_failed_before_import(category), "{category}");
        }
        for category in [
            "network",
            "server_refused",
            "secret_storage_mismatch",
            "backup_key_unreadable",
            "failed",
        ] {
            assert!(
                !recover_failed_before_import(category),
                "{category} may follow an import"
            );
        }

        let store = test_store("recover-before-import");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Recover, RecoveryFacts::unknown()).unwrap();
        marker.mutation_started().unwrap();
        marker.finish();
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let fresh = snapshot(
            FactsIdentity { lifecycle: 6, attempt: 0 },
            facts(None, false, false, false),
        );
        assert_eq!(
            reconcile_recover_stored(&store, &fresh, 6),
            RecoveryReconciliation::NoChange
        );
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn an_import_then_backup_failure_keeps_the_actual_effects() {
        let store = test_store("recover-import-then-backup-failure");
        let mut marker = SetupMarker::begin(
            &store,
            SetupAction::Recover,
            facts(Some("key-a"), true, false, false),
        )
        .unwrap();
        let attempt = marker.attempt();
        marker.mutation_started().unwrap();
        marker.result_known(Some(key_id("key-a"))).unwrap();
        drop(marker);

        let imported_only = snapshot(
            FactsIdentity { lifecycle: 6, attempt },
            facts(Some("key-a"), true, false, true),
        );
        assert_eq!(
            reconcile_recover_stored(&store, &imported_only, 6),
            RecoveryReconciliation::RecoveryPartlyApplied,
            "a verified session with no usable backup is a partial restore"
        );
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        assert_eq!(
            recovery_notice_state(
                RecoveryReconciliation::RecoveryPartlyApplied,
                &imported_only.facts
            ),
            "recovery_reconcile:partly_applied:1:0:1"
        );

        let healthy = snapshot(
            FactsIdentity { lifecycle: 6, attempt },
            facts(Some("key-a"), true, true, true),
        );
        assert_eq!(
            recover_reconciliation(&read_marker(&store), &healthy,
                FactsIdentity { lifecycle: 6, attempt }, false),
            RecoveryReconciliation::Reconciled
        );
        assert!(settle_marker(
            &store,
            FactsIdentity { lifecycle: 6, attempt },
            6,
            RecoveryReconciliation::Reconciled
        ));
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_stale_restore_result_does_not_touch_the_marker() {
        let store = test_store("recover-stale");
        let marker =
            SetupMarker::begin(&store, SetupAction::Recover, RecoveryFacts::unknown()).unwrap();
        let attempt = marker.attempt();
        drop(marker);
        let current = snapshot(
            FactsIdentity { lifecycle: 6, attempt },
            facts(Some("key-a"), true, true, true),
        );
        assert_eq!(
            reconcile_recover_stored(&store, &current, 7),
            RecoveryReconciliation::Unknown,
            "a result from another lifecycle cannot clear the marker"
        );
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));

        let older = snapshot(
            FactsIdentity { lifecycle: 6, attempt: attempt.saturating_sub(1) },
            facts(Some("key-a"), true, true, true),
        );
        assert_eq!(
            reconcile_recover_stored(&store, &older, 6),
            RecoveryReconciliation::Unknown,
            "a result from another attempt cannot clear the marker"
        );
        assert!(!settle_marker(&store, FactsIdentity { lifecycle: 6, attempt }, 6, RecoveryReconciliation::Unknown));
        assert!(matches!(read_marker(&store), MarkerState::Recorded(_)));
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);
    }

    fn write_ack(store: &Path, key: &str) {
        let record = KeyAcknowledgement { v: ACK_VERSION, key_id: key_id(key) };
        std::fs::write(
            store.join(KEY_ACK_FILE),
            serde_json::to_vec(&record).unwrap(),
        )
        .unwrap();
    }

    #[test]
    fn health_unknown_facts_stay_unknown() {
        let store = test_store("health-unknown");
        let identity = marker_identity(&store, 7);
        let fresh = FreshFacts {
            identity,
            facts: RecoveryFacts::unknown(),
            failure: Some(FactsFailure::Timeout),
        };
        let health = project_recovery_health(&store, &fresh, None, 7);
        assert_eq!(health.reconciliation, RecoveryReconciliation::Unknown);
        assert!(!health.facts_known);
        assert!(!health.key_known);
        assert!(!health.backup_exists_known);
        assert!(!health.backup_enabled_known);
        assert!(!health.own_cross_signed_known);
        assert_eq!(health.key_acknowledged, None);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn health_healthy_but_unacknowledged_is_not_reconciled() {
        let store = test_store("health-unacknowledged");
        let fresh = snapshot(
            marker_identity(&store, 4),
            facts(Some("key-a"), true, true, true),
        );
        let health = project_recovery_health(&store, &fresh, None, 4);
        assert_eq!(
            health.reconciliation,
            RecoveryReconciliation::KeyNotAcknowledged
        );
        assert_eq!(health.key_acknowledged, Some(false));
        assert!(health.facts_known);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn health_a_new_key_invalidates_the_old_acknowledgement() {
        let store = test_store("health-new-key");
        write_ack(&store, "key-a");
        let acknowledged = key_id("key-a");
        let fresh = snapshot(
            marker_identity(&store, 4),
            facts(Some("key-b"), true, true, true),
        );
        let health =
            project_recovery_health(&store, &fresh, Some(&acknowledged), 4);
        assert_eq!(
            health.reconciliation,
            RecoveryReconciliation::KeyNotAcknowledged
        );
        assert_eq!(health.key_acknowledged, Some(false));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn health_a_legacy_marker_stays_unknown() {
        let store = test_store("health-legacy");
        std::fs::write(store.join(SETUP_MARKER), b"").unwrap();
        let fresh = snapshot(
            marker_identity(&store, 3),
            facts(Some("key-a"), true, true, true),
        );
        let health = project_recovery_health(&store, &fresh, None, 3);
        assert_eq!(health.reconciliation, RecoveryReconciliation::Unknown);
        assert!(!health.reconciliation.clears_marker());
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn health_stale_lifecycle_and_attempt_payloads_stay_unknown() {
        let store = test_store("health-stale");
        let marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let attempt = marker.attempt();
        drop(marker);
        let acknowledged = key_id("key-a");

        let stale_lifecycle = snapshot(
            FactsIdentity { lifecycle: 9, attempt },
            facts(Some("key-a"), true, true, true),
        );
        let health = project_recovery_health(
            &store, &stale_lifecycle, Some(&acknowledged), 8,
        );
        assert_eq!(health.reconciliation, RecoveryReconciliation::Unknown);
        assert_eq!(health.key_acknowledged, None);
        assert!(!health.facts_known);

        let stale_attempt = snapshot(
            FactsIdentity { lifecycle: 8, attempt: attempt + 1 },
            facts(Some("key-a"), true, true, true),
        );
        let health = project_recovery_health(
            &store, &stale_attempt, Some(&acknowledged), 8,
        );
        assert_eq!(health.reconciliation, RecoveryReconciliation::Unknown);
        assert_eq!(health.key_acknowledged, None);
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn a_completed_result_is_reported_until_a_matching_reconciliation_clears_it() {
        let store = test_store("result-known");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let attempt = marker.attempt();
        marker.mutation_started().unwrap();
        marker.result_known(None).unwrap();
        drop(marker);
        let first = next_bridge_id();
        assert!(
            interrupted_setup_to_report(&store, first, 1),
            "a completed setup still has to prove its key was saved"
        );
        assert_eq!(phase_on_disk(&store), Some(SetupPhase::ResultKnown));

        acknowledge_interrupted_setup(&store);
        assert!(
            store.join(SETUP_MARKER).exists(),
            "displaying a prompt never acknowledges a completed key"
        );
        assert!(
            !acknowledge_reconciled_attempt(&store, attempt + 1),
            "a non-matching attempt stays untouched"
        );
        assert!(store.join(SETUP_MARKER).exists());
        assert!(acknowledge_reconciled_attempt(&store, attempt));
        assert!(!store.join(SETUP_MARKER).exists());
        assert!(!interrupted_setup_to_report(&store, first, 2), "reconciled: gone");
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn health_projection_reads_without_mutating_recovery_state() {
        let store = test_store("health-read-only");
        let acknowledged = key_id("key-a");
        let marker = marker_for_key(&store, &acknowledged);
        drop(marker);
        write_ack(&store, "key-a");
        let marker_before = marker_bytes(&store);
        let ack_path = store.join(KEY_ACK_FILE);
        let ack_before = std::fs::read(&ack_path).unwrap();

        let fresh = snapshot(
            marker_identity(&store, 5),
            facts(Some("key-a"), true, true, true),
        );
        let health =
            project_recovery_health(&store, &fresh, Some(&acknowledged), 5);
        assert_eq!(health.reconciliation, RecoveryReconciliation::Reconciled);
        assert_eq!(health.key_acknowledged, Some(true));
        assert_eq!(health.facts_known, true);
        assert_eq!(
            marker_bytes(&store),
            marker_before,
            "a health read must not settle the marker"
        );
        assert_eq!(
            std::fs::read(&ack_path).unwrap(),
            ack_before,
            "a health read must not rewrite the acknowledgement"
        );
        acknowledge_interrupted_setup(&store);
        let _ = std::fs::remove_dir_all(&store);
    }

    fn an_interrupted_setup_is_reported_across_restarts_until_settled() {
        let dir = std::env::temp_dir()
            .join(format!("lightning-recovery-marker-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let store = dir.as_path();
        let first = next_bridge_id();
        assert!(!interrupted_setup_to_report(store, first, 1), "no marker, nothing to report");

        let marker = start_marker(store);
        assert!(!interrupted_setup_to_report(store, first, 1), "still running");
        drop(marker);
        assert!(interrupted_setup_to_report(store, first, 1), "an aborted action is reported");
        assert!(!interrupted_setup_to_report(store, first, 1), "a sync restart does not repeat it");
        let second = next_bridge_id();
        assert_ne!(first, second);
        assert!(interrupted_setup_to_report(store, second, 1), "a new bridge reports it again");
        assert!(interrupted_setup_to_report(store, second, 2), "next lifecycle, same bridge");
        acknowledge_interrupted_setup(store);
        assert!(
            interrupted_setup_to_report(store, second, 3),
            "displaying the prompt is not acknowledgement"
        );
        assert!(store.join(SETUP_MARKER).exists());

        let identity = marker_identity(store, 3);
        assert!(settle_marker(store, identity, 3, RecoveryReconciliation::NoChange));
        assert!(!store.join(SETUP_MARKER).exists(), "settlement clears the marker");
        assert!(!interrupted_setup_to_report(store, second, 4), "settled: gone");

        std::fs::write(store.join(SETUP_MARKER), b"").unwrap();
        assert!(interrupted_setup_to_report(store, second, 5));
        acknowledge_interrupted_setup(store);
        assert!(
            store.join(SETUP_MARKER).exists(),
            "a legacy marker needs reconciliation, not a displayed prompt"
        );

        assert!(SetupMarker::begin(Path::new(""), SetupAction::Enable, RecoveryFacts::unknown()).is_err());
        assert!(!interrupted_setup_to_report(Path::new(""), second, 6));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_successful_key_identity_stays_until_acknowledged() {
        let store = test_store("success-interrupted");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        marker.mutation_started().unwrap();
        let post = SsssKeyId::public("new-public-key-id").unwrap();
        marker.result_known(Some(post.clone())).unwrap();
        drop(marker);

        match read_marker(&store) {
            MarkerState::Recorded(record) => {
                assert_eq!(record.phase, SetupPhase::ResultKnown);
                assert_eq!(record.post_key_id, Some(post.clone()));
            }
            other => panic!("expected the result-known record, got {other:?}"),
        }
        let bridge = next_bridge_id();
        assert!(interrupted_setup_to_report(&store, bridge, 1));
        acknowledge_interrupted_setup(&store);
        assert!(
            matches!(read_marker(&store), MarkerState::Recorded(_)),
            "displaying the key is not acknowledging that it was saved"
        );
        assert!(
            interrupted_setup_to_report(&store, bridge, 2),
            "an unacknowledged key is reported again after a restart"
        );
        let attempt = match read_marker(&store) {
            MarkerState::Recorded(record) => Some(record.attempt),
            _ => None,
        };
        assert_eq!(
            record_key_acknowledgement(&store, &post, Some(&post), attempt),
            AckOutcome::Recorded
        );
        assert_eq!(acknowledged_key(&store), Some(post));
        assert!(matches!(read_marker(&store), MarkerState::Absent));
        assert!(!interrupted_setup_to_report(&store, bridge, 3));
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn acknowledgement_without_a_known_result_keeps_interruption_reportable() {
        for action in [SetupAction::Enable, SetupAction::ResetKey] {
            for phase in [SetupPhase::MutationStarted, SetupPhase::ResultKnown] {
                let store = test_store("ack-unknown-result");
                let key = key_id("public-key-a");
                let mut marker =
                    SetupMarker::begin(&store, action, RecoveryFacts::unknown()).unwrap();
                let attempt = marker.attempt();
                marker.mutation_started().unwrap();
                if phase == SetupPhase::ResultKnown {
                    marker.result_known(None).unwrap();
                }
                drop(marker);
                let before = marker_bytes(&store);

                fail_next_replace();
                assert_eq!(
                    record_key_acknowledgement(&store, &key, Some(&key), Some(attempt)),
                    AckOutcome::Storage
                );
                assert_eq!(acknowledged_key(&store), None);
                assert_eq!(marker_bytes(&store), before);

                assert_eq!(
                    record_key_acknowledgement(&store, &key, Some(&key), Some(attempt)),
                    AckOutcome::ReconciliationPending
                );
                assert!(AckOutcome::ReconciliationPending.recorded());
                assert_eq!(acknowledged_key(&store), Some(key));
                assert_eq!(marker_bytes(&store), before);
                assert_eq!(phase_on_disk(&store), Some(phase));
                let bridge = next_bridge_id();
                assert!(interrupted_setup_to_report(&store, bridge, 1));
                acknowledge_interrupted_setup(&store);
                assert!(interrupted_setup_to_report(&store, bridge, 2));
                let _ = std::fs::remove_dir_all(&store);
            }
        }
    }

}
