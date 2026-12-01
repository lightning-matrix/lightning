
use std::path::{Path, PathBuf};

use matrix_sdk::encryption::recovery::RecoveryError;
use matrix_sdk::encryption::secret_storage::{ImportError, SecretStorageError};
use matrix_sdk_base::crypto::secret_storage::DecodeError;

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

static SETUP_IN_FLIGHT: std::sync::Mutex<std::collections::BTreeSet<PathBuf>> =
    std::sync::Mutex::new(std::collections::BTreeSet::new());

fn marker_path(store: &Path) -> Option<PathBuf> {
    (!store.as_os_str().is_empty()).then(|| store.join(SETUP_MARKER))
}

pub(crate) struct SetupMarker {
    store: PathBuf,
    finished: bool,
}

impl SetupMarker {
    pub(crate) fn start(store: &Path) -> Self {
        if let Some(path) = marker_path(store) {
            let _ = std::fs::write(path, b"");
        }
        if let Ok(mut running) = SETUP_IN_FLIGHT.lock() {
            running.insert(store.to_path_buf());
        }
        Self { store: store.to_path_buf(), finished: false }
    }

    pub(crate) fn finish(mut self) {
        if let Some(path) = marker_path(&self.store) {
            let _ = std::fs::remove_file(path);
        }
        self.finished = true;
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
    if let Some(path) = marker_path(store) {
        let _ = std::fs::remove_file(path);
    }
    if let Ok(mut reported) = SETUP_REPORTED.lock() {
        reported.remove(store);
    }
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
}
