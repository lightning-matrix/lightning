
use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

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

static SETUP_IN_FLIGHT: std::sync::Mutex<std::collections::BTreeSet<PathBuf>> =
    std::sync::Mutex::new(std::collections::BTreeSet::new());

static NEXT_ATTEMPT: AtomicU64 = AtomicU64::new(1);
static NEXT_TEMP: AtomicU64 = AtomicU64::new(1);

fn marker_path(store: &Path) -> Option<PathBuf> {
    (!store.as_os_str().is_empty()).then(|| store.join(SETUP_MARKER))
}

/// The key-minting routes a marker can describe. `Unknown` is only written by
/// the compatibility `start` call site, which cannot pass its action yet.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub(crate) enum SetupAction {
    Enable,
    ResetKey,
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

/// Read the marker without trusting it: anything outside the versioned,
/// allow-listed schema is `Unknown`, never a successful baseline.
pub(crate) fn read_marker(store: &Path) -> MarkerState {
    let Some(path) = marker_path(store) else {
        return MarkerState::Absent;
    };
    let Ok(meta) = fs::metadata(&path) else {
        return MarkerState::Absent;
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

fn next_attempt(store: &Path) -> u64 {
    let previous = match read_marker(store) {
        MarkerState::Recorded(record) => record.attempt,
        MarkerState::Absent | MarkerState::Unknown => 0,
    };
    NEXT_ATTEMPT
        .fetch_add(1, Ordering::Relaxed)
        .max(previous.saturating_add(1))
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|elapsed| elapsed.as_millis().min(u128::from(u64::MAX)) as u64)
        .unwrap_or(0)
}

fn write_record(path: &Path, record: &SetupRecord) -> io::Result<()> {
    let body = serde_json::to_vec(record)
        .map_err(|err| io::Error::new(io::ErrorKind::InvalidData, err))?;
    let parent = path
        .parent()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "marker has no directory"))?;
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
    if let Err(err) = replace_file(&tmp, path) {
        let _ = fs::remove_file(&tmp);
        return Err(err);
    }
    sync_parent(path);
    Ok(())
}

#[cfg(not(windows))]
fn replace_file(tmp: &Path, path: &Path) -> io::Result<()> {
    fs::rename(tmp, path)
}

#[cfg(windows)]
fn replace_file(tmp: &Path, path: &Path) -> io::Result<()> {
    // `rename` on Windows refuses an existing destination.
    if path.exists() {
        fs::remove_file(path)?;
    }
    fs::rename(tmp, path)
}

fn sync_parent(path: &Path) {
    #[cfg(unix)]
    if let Some(parent) = path.parent() {
        if let Ok(dir) = fs::File::open(parent) {
            let _ = dir.sync_all();
        }
    }
    #[cfg(not(unix))]
    let _ = path;
}

pub(crate) struct SetupMarker {
    store: PathBuf,
    record: SetupRecord,
}

impl SetupMarker {
    /// Write the prepared record before any SDK call. `Err` leaves the old
    /// marker untouched and means the caller must not start a mutation.
    pub(crate) fn begin(
        store: &Path,
        action: SetupAction,
        pre: RecoveryFacts,
    ) -> io::Result<Self> {
        let path = marker_path(store)
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "no account store"))?;
        let record = SetupRecord {
            v: MARKER_VERSION,
            action,
            phase: SetupPhase::Prepared,
            attempt: next_attempt(store),
            pre,
            post_key_id: None,
            started_ms: now_ms(),
        };
        write_record(&path, &record)?;
        if let Ok(mut running) = SETUP_IN_FLIGHT.lock() {
            running.insert(store.to_path_buf());
        }
        Ok(Self { store: store.to_path_buf(), record })
    }

    /// Compatibility for the current caller, which does not pass its action.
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

    pub(crate) fn attempt(&self) -> u64 {
        self.record.attempt
    }

    pub(crate) fn phase(&self) -> SetupPhase {
        self.record.phase
    }

    fn advance(&mut self, phase: SetupPhase, post_key_id: Option<SsssKeyId>) -> io::Result<()> {
        let path = marker_path(&self.store)
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "no account store"))?;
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
        if let MarkerState::Recorded(current) = read_marker(&self.store) {
            if current.attempt == self.record.attempt {
                if let Some(path) = marker_path(&self.store) {
                    let _ = fs::remove_file(path);
                }
            }
        }
    }

    /// Clear the marker only when the action completed. An error can follow a
    /// committed remote change whose key was never shown, so it stays
    /// reportable at the next start instead.
    pub(crate) fn finish_on(self, succeeded: bool) {
        if succeeded {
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

static SETUP_REPORTED: std::sync::Mutex<std::collections::BTreeMap<PathBuf, (u64, u64)>> =
    std::sync::Mutex::new(std::collections::BTreeMap::new());

static NEXT_BRIDGE_ID: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);

pub(crate) fn next_bridge_id() -> u64 {
    NEXT_BRIDGE_ID.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
}

pub(crate) fn interrupted_setup_to_report(store: &Path, bridge: u64, lifecycle: u64) -> bool {
    let Some(path) = marker_path(store) else {
        return false;
    };
    if SETUP_IN_FLIGHT
        .lock()
        .map(|running| running.contains(store))
        .unwrap_or(false)
    {
        return false;
    }
    if !path.exists() {
        return false;
    }
    if matches!(
        read_marker(store),
        MarkerState::Recorded(record) if record.phase == SetupPhase::ResultKnown
    ) {
        return false;
    }
    let Ok(mut reported) = SETUP_REPORTED.lock() else {
        return true;
    };
    if reported.get(store) == Some(&(bridge, lifecycle)) {
        return false;
    }
    reported.insert(store.to_path_buf(), (bridge, lifecycle));
    true
}

pub(crate) fn acknowledge_interrupted_setup(store: &Path) {
    // Displaying an interruption prompt is not acknowledgement of a key.
    if matches!(
        read_marker(store),
        MarkerState::Recorded(record) if record.phase == SetupPhase::ResultKnown
    ) {
        return;
    }
    if let Some(path) = marker_path(store) {
        let _ = std::fs::remove_file(path);
    }
    if let Ok(mut reported) = SETUP_REPORTED.lock() {
        reported.remove(store);
    }
}

/// Clear a completed attempt only when reconciliation positively matched its
/// identity; any other attempt, phase or legacy marker stays untouched.
pub(crate) fn acknowledge_reconciled_attempt(store: &Path, attempt: u64) -> bool {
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

#[cfg(test)]
mod tests {
    use super::*;
    use matrix_sdk_base::crypto::secret_storage::SecretStorageKey;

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
    fn a_failed_setup_keeps_the_marker_and_a_successful_one_clears_it() {
        let dir = std::env::temp_dir().join(format!(
            "lightning-recovery-marker-outcome-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let store = dir.as_path();
        let bridge = next_bridge_id();

        SetupMarker::start(store).finish_on(false);
        assert!(
            interrupted_setup_to_report(store, bridge, 1),
            "an error after the key is minted must stay reportable"
        );
        acknowledge_interrupted_setup(store);

        SetupMarker::start(store).finish_on(true);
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

    #[test]
    fn a_completed_cross_signing_result_is_not_an_interruption_and_only_a_matching_reconciliation_clears_it() {
        let store = test_store("result-known");
        let mut marker =
            SetupMarker::begin(&store, SetupAction::Enable, RecoveryFacts::unknown()).unwrap();
        let attempt = marker.attempt();
        marker.mutation_started().unwrap();
        marker.result_known(None).unwrap();
        drop(marker);
        assert!(
            !interrupted_setup_to_report(&store, next_bridge_id(), 1),
            "a completed result is not an interrupted attempt"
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
        let _ = std::fs::remove_dir_all(&store);
    }

    #[test]
    fn an_interrupted_setup_is_reported_until_acknowledged_and_a_running_one_never() {
        let dir = std::env::temp_dir()
            .join(format!("lightning-recovery-marker-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let store = dir.as_path();
        let first = next_bridge_id();
        assert!(!interrupted_setup_to_report(store, first, 1), "no marker, nothing to report");

        let marker = SetupMarker::start(store);
        assert!(!interrupted_setup_to_report(store, first, 1), "still running");
        drop(marker);
        assert!(interrupted_setup_to_report(store, first, 1), "an aborted action is reported");
        assert!(!interrupted_setup_to_report(store, first, 1), "a sync restart does not repeat it");
        let second = next_bridge_id();
        assert_ne!(first, second);
        assert!(interrupted_setup_to_report(store, second, 1), "a new bridge reports it again");
        assert!(interrupted_setup_to_report(store, second, 2), "next lifecycle, same bridge");
        acknowledge_interrupted_setup(store);
        assert!(!interrupted_setup_to_report(store, second, 3), "acknowledged: gone");

        SetupMarker::start(store).finish();
        assert!(!interrupted_setup_to_report(store, second, 4), "a reported action left nothing");

        std::fs::write(store.join(SETUP_MARKER), b"").unwrap();
        assert!(interrupted_setup_to_report(store, second, 5));
        acknowledge_interrupted_setup(store);

        SetupMarker::start(Path::new("")).finish();
        assert!(!interrupted_setup_to_report(Path::new(""), second, 6));
        let _ = std::fs::remove_dir_all(&dir);
    }

    fn test_store(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!(
            "lightning-recovery-{name}-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn marker_bytes(store: &Path) -> Vec<u8> {
        std::fs::read(store.join(SETUP_MARKER)).expect("marker file")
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
        let marker = SetupMarker::start(&store);
        let value: serde_json::Value = serde_json::from_slice(&marker_bytes(&store))
            .expect("the marker must be a JSON record, not an empty file");
        assert_eq!(value["v"], 1);
        assert_eq!(value["action"], "unknown");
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
        let marker = SetupMarker::start(&store);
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
}
